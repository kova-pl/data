#include "arrow.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

extern bool keel_utf8_validate(const uint8_t *data, size_t len);
extern bool keel_rt_audit_allow_alloc(void);
extern void keel_rt_audit_resize(size_t old_size, size_t new_size);

/* FFI statuses mapped to ArrowError in interop.keel. */
enum ArrowStatus {
    ARROW_OK = 0,
    ARROW_OOM = 1,
    ARROW_BITMAP = 2,
    ARROW_VIEW = 3,
    ARROW_SCHEMA = 4,
    ARROW_ARRAY = 5,
    ARROW_TYPE = 6,
    ARROW_RELEASED = 7,
};

typedef union {
    max_align_t align;
    size_t size;
} Allocation;

static void *allocate(size_t count, size_t width) {
    if (!count || count > (SIZE_MAX - sizeof(Allocation)) / width ||
        !keel_rt_audit_allow_alloc()) return NULL;
    size_t size = sizeof(Allocation) + count * width;
    Allocation *allocation = calloc(1, size);
    if (!allocation) return NULL;
    allocation->size = size;
    keel_rt_audit_resize(0, size);
    return allocation + 1;
}

static void dispose(const void *ptr) {
    if (!ptr) return;
    Allocation *allocation = (Allocation *)ptr - 1;
    keel_rt_audit_resize(allocation->size, 0);
    free(allocation);
}

static bool readable(const void *ptr, int64_t count, size_t width, size_t align) {
    if (count < 0 || (uint64_t)count > (size_t)PTRDIFF_MAX / width) return false;
    if (!ptr) return count == 0;
    uintptr_t address = (uintptr_t)ptr;
    size_t bytes = (size_t)count * width;
    return address % align == 0 && (!bytes || bytes - 1 <= UINTPTR_MAX - address);
}

typedef struct {
    const int64_t *sizes;
    int64_t remaining;
    int64_t schema_children_len;
    int64_t array_children_len;
} Bounds;

static bool take_bounds(Bounds *bounds, int64_t count, const int64_t **sizes) {
    *sizes = NULL;
    if (!bounds) return true;
    if (count > bounds->remaining) return false;
    *sizes = bounds->sizes;
    bounds->sizes += count;
    bounds->remaining -= count;
    return true;
}

static bool check_buffer(const void *ptr, int64_t count, size_t width,
                         const int64_t *sizes, int64_t index) {
    return readable(ptr, count, width, 1) &&
        (!sizes || (readable(ptr, sizes[index], 1, 1) &&
                    (size_t)sizes[index] >= (size_t)count * width));
}

static int32_t check_schema(const struct ArrowSchema *schema) {
    if (!readable(schema, 1, sizeof(*schema), _Alignof(struct ArrowSchema)))
        return ARROW_SCHEMA;
    if (!schema->release) return ARROW_RELEASED;
    if (!schema->format ||
        !readable(schema->children, schema->n_children, sizeof(*schema->children),
                  _Alignof(struct ArrowSchema *))) return ARROW_SCHEMA;
    if (schema->dictionary || schema->metadata) return ARROW_TYPE;
    if (schema->name &&
        !keel_utf8_validate((const uint8_t *)schema->name, strlen(schema->name)))
        return ARROW_SCHEMA;
    return ARROW_OK;
}

static int32_t check_array(const struct ArrowArray *array) {
    if (!readable(array, 1, sizeof(*array), _Alignof(struct ArrowArray))) return ARROW_ARRAY;
    if (!array->release) return ARROW_RELEASED;
    if (array->dictionary) return ARROW_TYPE;
    if (array->length < 0 || array->offset < 0 || array->offset > INT64_MAX - array->length ||
        array->null_count < -1 || array->null_count > array->length ||
        !readable(array->buffers, array->n_buffers, sizeof(*array->buffers),
                  _Alignof(const void *)) ||
        !readable(array->children, array->n_children, sizeof(*array->children),
                  _Alignof(struct ArrowArray *))) return ARROW_ARRAY;
    return ARROW_OK;
}

typedef struct {
    size_t width; /* Zero denotes bit-packed booleans. */
    bool view;
    bool utf8;
} Layout;

static bool parse_int32(const char **cursor, int32_t *result) {
    const char *p = *cursor;
    bool negative = *p == '-';
    if (negative) ++p;
    if (*p < '0' || *p > '9') return false;
    int64_t value = 0;
    do {
        value = value * 10 + (*p++ - '0');
        if (value > (int64_t)INT32_MAX + negative) return false;
    } while (*p >= '0' && *p <= '9');
    *result = (int32_t)(negative ? -value : value);
    *cursor = p;
    return true;
}

static bool parse_layout(const char *format, Layout *layout) {
    if (!strcmp(format, KEEL_ARROW_FORMAT_BOOL)) {
        *layout = (Layout){0};
    } else if (!strcmp(format, KEEL_ARROW_FORMAT_INT64) ||
               !strcmp(format, KEEL_ARROW_FORMAT_FLOAT64) ||
               !strcmp(format, KEEL_ARROW_FORMAT_TIMESTAMP_NS)) {
        *layout = (Layout){.width = 8};
    } else if (!strcmp(format, KEEL_ARROW_FORMAT_UTF8_VIEW) ||
               !strcmp(format, KEEL_ARROW_FORMAT_BINARY_VIEW)) {
        *layout = (Layout){.width = KEEL_ARROW_VIEW_BYTES, .view = true,
                           .utf8 = !strcmp(format, KEEL_ARROW_FORMAT_UTF8_VIEW)};
    } else if (!strncmp(format, KEEL_ARROW_FORMAT_DECIMAL128_PREFIX, 2)) {
        const char *p = format + 2;
        int32_t precision, scale;
        if (!parse_int32(&p, &precision) || precision < 1 || precision > 38 ||
            *p++ != ',' || !parse_int32(&p, &scale) ||
            (*p && strcmp(p, KEEL_ARROW_FORMAT_DECIMAL128_SUFFIX))) return false;
        *layout = (Layout){.width = 16};
    } else {
        return false;
    }
    return true;
}

static int64_t bitmap_bytes(int64_t rows) {
    return rows / 8 + (rows % 8 != 0);
}

static bool bit(const uint8_t *bits, int64_t row) {
    return (bits[row / 8] >> (row % 8)) & 1u;
}

static void set_bit(uint8_t *bits, int64_t row) {
    bits[row / 8] |= (uint8_t)(1u << (row % 8));
}

static int32_t check_bitmap(const struct ArrowArray *array, const int64_t *sizes) {
    const void *bitmap = array->buffers[0];
    int64_t end = array->length ? array->offset + array->length : 0;
    int64_t needed = bitmap || array->null_count != 0 ? bitmap_bytes(end) : 0;
    return check_buffer(bitmap, needed, 1, sizes, 0) ? ARROW_OK : ARROW_BITMAP;
}

static int64_t count_nulls(const uint8_t *bitmap, int64_t start, int64_t length) {
    if (!bitmap) return 0;
    int64_t count = 0;
    for (int64_t row = start; row < start + length; ++row) count += !bit(bitmap, row);
    return count;
}

static uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static int64_t variadic_size(const struct ArrowArray *array, int64_t index) {
    const uint8_t *sizes = array->buffers[array->n_buffers - 1];
    int64_t size;
    memcpy(&size, sizes + (size_t)index * sizeof(size), sizeof(size));
    return size;
}

static bool check_view(const struct ArrowArray *array, const uint8_t *slot, bool utf8) {
    int32_t len;
    memcpy(&len, slot, sizeof(len));
    if (len < 0) return false;
    const uint8_t *bytes = slot + sizeof(len);
    if (len <= KEEL_ARROW_VIEW_INLINE_BYTES) {
        for (int32_t i = len; i < KEEL_ARROW_VIEW_INLINE_BYTES; ++i)
            if (bytes[i]) return false;
    } else {
        uint32_t index = read_le32(slot + 8);
        uint32_t offset = read_le32(slot + 12);
        if (index > INT32_MAX || index >= (uint64_t)(array->n_buffers - 3) ||
            offset > INT32_MAX || (int64_t)offset + len > variadic_size(array, index))
            return false;
        bytes = (const uint8_t *)array->buffers[2 + (int64_t)index] + offset;
        if (memcmp(bytes, slot + sizeof(len), 4)) return false;
    }
    return !utf8 || keel_utf8_validate(bytes, (size_t)len);
}

static int32_t check_column(const struct ArrowSchema *schema, const struct ArrowArray *array,
                            int64_t parent_end, Bounds *bounds) {
    int32_t status = check_schema(schema);
    if (status) return status;
    status = check_array(array);
    if (status) return status;
    if (schema->n_children || array->n_children || array->length < parent_end) return ARROW_ARRAY;

    Layout layout;
    if (!parse_layout(schema->format, &layout)) return ARROW_TYPE;
    const int64_t *sizes;
    if ((layout.view ? array->n_buffers < 3 : array->n_buffers != 2) ||
        !take_bounds(bounds, array->n_buffers, &sizes)) return ARROW_ARRAY;

    status = check_bitmap(array, sizes);
    if (status) return status;
    const uint8_t *bitmap = array->buffers[0];
    int64_t nulls = count_nulls(bitmap, array->offset, array->length);
    if ((nulls && !(schema->flags & ARROW_FLAG_NULLABLE)) ||
        (array->null_count >= 0 && array->null_count != nulls)) return ARROW_BITMAP;

    int64_t end = array->offset + array->length;
    int64_t slots = array->length ? end : 0;
    if (!check_buffer(array->buffers[1], layout.width ? slots : bitmap_bytes(slots),
                      layout.width ? layout.width : 1, sizes, 1)) return ARROW_ARRAY;
    if (!layout.view) return ARROW_OK;

    int64_t n_variadic = array->n_buffers - 3;
    if (!check_buffer(array->buffers[array->n_buffers - 1], n_variadic, sizeof(int64_t),
                      sizes, array->n_buffers - 1)) return ARROW_VIEW;
    for (int64_t i = 0; i < n_variadic; ++i)
        if (!check_buffer(array->buffers[i + 2], variadic_size(array, i), 1, sizes, i + 2))
            return ARROW_VIEW;

    const uint8_t *slots_data = array->buffers[1];
    for (int64_t row = array->offset; row < end; ++row) {
        if (bitmap && !bit(bitmap, row)) continue;
        if (!check_view(array, slots_data + (size_t)row * layout.width, layout.utf8))
            return ARROW_VIEW;
    }
    return ARROW_OK;
}

static int32_t validate(const struct ArrowSchema *schema, const struct ArrowArray *array,
                        Bounds *bounds) {
    int32_t status = check_schema(schema);
    if (status) return status;
    status = check_array(array);
    if (status) return status;
    if (strcmp(schema->format, KEEL_ARROW_FORMAT_STRUCT)) return ARROW_TYPE;
    if (schema->n_children != array->n_children || array->n_buffers != 1) return ARROW_ARRAY;

    const int64_t *sizes;
    if (!take_bounds(bounds, 1, &sizes) ||
        (bounds && (schema->n_children > bounds->schema_children_len ||
                    array->n_children > bounds->array_children_len ||
                    array->n_children > bounds->remaining / 2))) return ARROW_ARRAY;

    status = check_bitmap(array, sizes);
    if (status) return status;
    if (array->null_count > 0 || count_nulls(array->buffers[0], array->offset, array->length))
        return ARROW_BITMAP;

    int64_t end = array->offset + array->length;
    for (int64_t i = 0; i < array->n_children; ++i) {
        if (bounds && bounds->remaining < 2) return ARROW_ARRAY;
        status = check_column(schema->children[i], array->children[i], end, bounds);
        if (status) return status;
    }
    return bounds && bounds->remaining ? ARROW_ARRAY : ARROW_OK;
}

int32_t keel_arrow_validate(const struct ArrowSchema *schema, const struct ArrowArray *array) {
    return validate(schema, array, NULL);
}

int32_t keel_arrow_validate_checked(const struct ArrowSchema *schema, const struct ArrowArray *array,
                                    const int64_t *sizes, int64_t n_sizes,
                                    int64_t schema_children_len, int64_t array_children_len) {
    if (n_sizes < 1 || !readable(sizes, n_sizes, sizeof(*sizes), _Alignof(int64_t)))
        return ARROW_ARRAY;
    Bounds bounds = {sizes, n_sizes, schema_children_len, array_children_len};
    return validate(schema, array, &bounds);
}

static void release_owned_schema(struct ArrowSchema *schema) {
    schema->release = NULL;
    if (schema->children) {
        for (int64_t i = 0; i < schema->n_children; ++i) {
            struct ArrowSchema *child = schema->children[i];
            if (child && child->release) child->release(child);
            dispose(child);
        }
    }
    dispose(schema->children);
    dispose(schema->format);
    dispose(schema->name);
}

static void release_owned_array(struct ArrowArray *array) {
    array->release = NULL;
    if (array->children) {
        for (int64_t i = 0; i < array->n_children; ++i) {
            struct ArrowArray *child = array->children[i];
            if (child && child->release) child->release(child);
            dispose(child);
        }
    }
    if (array->buffers) {
        for (int64_t i = 0; i < array->n_buffers; ++i) dispose(array->buffers[i]);
    }
    dispose(array->children);
    dispose(array->buffers);
}

int32_t keel_arrow_release_schema(struct ArrowSchema *schema) {
    if (!readable(schema, 1, sizeof(*schema), _Alignof(struct ArrowSchema))) return ARROW_SCHEMA;
    if (!schema->release) return ARROW_RELEASED;
    schema->release(schema);
    return ARROW_OK;
}

int32_t keel_arrow_release_array(struct ArrowArray *array) {
    if (!readable(array, 1, sizeof(*array), _Alignof(struct ArrowArray))) return ARROW_ARRAY;
    if (!array->release) return ARROW_RELEASED;
    array->release(array);
    return ARROW_OK;
}

static void *copy_bytes(const void *source, size_t bytes) {
    void *copy = allocate(bytes, 1);
    if (copy) memcpy(copy, source, bytes);
    return copy;
}

static bool copy_schema(const struct ArrowSchema *source, struct ArrowSchema *out) {
    out->release = release_owned_schema;
    out->flags = source->flags;
    out->format = copy_bytes(source->format, strlen(source->format) + 1);
    if (!out->format) return false;
    if (source->name) out->name = copy_bytes(source->name, strlen(source->name) + 1);
    return !source->name || out->name;
}

/* Rebase the selected rows to zero. View references keep their indices and
 * byte offsets because the export owns copies of the variadic buffers. */
static bool copy_column(const struct ArrowSchema *schema, const struct ArrowArray *source,
                        int64_t parent_offset, int64_t length, struct ArrowArray *out) {
    Layout layout = {0};
    if (!parse_layout(schema->format, &layout)) return false;
    int64_t start = source->offset + parent_offset;
    const uint8_t *bitmap = source->buffers[0];
    int64_t nulls = count_nulls(bitmap, start, length);
    *out = (struct ArrowArray){.length = length, .null_count = nulls,
        .n_buffers = source->n_buffers, .release = release_owned_array};
    out->buffers = allocate((size_t)out->n_buffers, sizeof(*out->buffers));
    if (!out->buffers) return false;

    uint8_t *validity = NULL;
    if (nulls) {
        validity = allocate((size_t)bitmap_bytes(length), 1);
        if (!validity) return false;
        out->buffers[0] = validity;
    }
    if (length) {
        size_t bytes = layout.width ? (size_t)length * layout.width : (size_t)bitmap_bytes(length);
        uint8_t *values = allocate(bytes, 1);
        if (!values) return false;
        out->buffers[1] = values;

        const uint8_t *input = source->buffers[1];
        for (int64_t row = 0; row < length; ++row) {
            int64_t physical = start + row;
            if (bitmap && !bit(bitmap, physical)) continue;
            if (validity) set_bit(validity, row);
            if (layout.width) {
                memcpy(values + (size_t)row * layout.width,
                       input + (size_t)physical * layout.width, layout.width);
            } else if (bit(input, physical)) {
                set_bit(values, row);
            }
        }
    }

    if (layout.view) {
        int64_t n_variadic = out->n_buffers - 3;
        for (int64_t i = 0; i < n_variadic; ++i) {
            size_t size = (size_t)variadic_size(source, i);
            if (!size) continue;
            out->buffers[i + 2] = copy_bytes(source->buffers[i + 2], size);
            if (!out->buffers[i + 2]) return false;
        }
        int64_t last = out->n_buffers - 1;
        if (n_variadic) {
            out->buffers[last] = copy_bytes(source->buffers[last],
                                           (size_t)n_variadic * sizeof(int64_t));
            if (!out->buffers[last]) return false;
        }
    }
    return true;
}

static bool copy_batch(const struct ArrowSchema *schema, const struct ArrowArray *array,
                       struct ArrowSchema *out_schema, struct ArrowArray *out_array) {
    if (!copy_schema(schema, out_schema)) return false;
    int64_t n = array->n_children;
    out_schema->n_children = n;
    *out_array = (struct ArrowArray){.length = array->length, .n_buffers = 1,
        .n_children = n, .release = release_owned_array};
    out_array->buffers = allocate(1, sizeof(*out_array->buffers));
    if (!out_array->buffers) return false;
    if (!n) return true;
    out_schema->children = allocate((size_t)n, sizeof(*out_schema->children));
    out_array->children = allocate((size_t)n, sizeof(*out_array->children));
    if (!out_schema->children || !out_array->children) return false;

    for (int64_t i = 0; i < n; ++i) {
        struct ArrowSchema *field = allocate(1, sizeof(*field));
        struct ArrowArray *column = allocate(1, sizeof(*column));
        out_schema->children[i] = field;
        out_array->children[i] = column;
        if (!field || !column || !copy_schema(schema->children[i], field) ||
            !copy_column(schema->children[i], array->children[i], array->offset,
                         array->length, column)) return false;
    }
    return true;
}

int32_t keel_arrow_export(const struct ArrowSchema *schema, const struct ArrowArray *array,
                          struct ArrowSchema *out_schema, struct ArrowArray *out_array) {
    if (!readable(out_schema, 1, sizeof(*out_schema), _Alignof(struct ArrowSchema)))
        return ARROW_SCHEMA;
    if (!readable(out_array, 1, sizeof(*out_array), _Alignof(struct ArrowArray)))
        return ARROW_ARRAY;
    uintptr_t s = (uintptr_t)out_schema, a = (uintptr_t)out_array;
    if ((s <= a ? a - s < sizeof(*out_schema) : s - a < sizeof(*out_array)) ||
        out_schema->release || out_array->release) return ARROW_ARRAY;

    *out_schema = (struct ArrowSchema){0};
    *out_array = (struct ArrowArray){0};
    int32_t status = validate(schema, array, NULL);
    if (status) return status;

    struct ArrowSchema schema_copy = {0};
    struct ArrowArray array_copy = {0};
    if (!copy_batch(schema, array, &schema_copy, &array_copy)) {
        if (schema_copy.release) schema_copy.release(&schema_copy);
        if (array_copy.release) array_copy.release(&array_copy);
        return ARROW_OOM;
    }
    *out_schema = schema_copy;
    *out_array = array_copy;
    return ARROW_OK;
}
