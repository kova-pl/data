#include "arrow.h"
#include "columnar.h"

#include <stdio.h>
#include <string.h>

static const char *const formats[] = {"b", "l", "g", NULL, "tsn:", "vu", "vz"};

static void release_field(struct ArrowSchema *schema) {
    schema->release = NULL;
    col_free(schema->private_data);
}

static void release_schema(struct ArrowSchema *schema) {
    schema->release = NULL;
    for (int64_t i = 0; i < schema->n_children; ++i) {
        struct ArrowSchema *child = schema->children[i];
        if (child->release) child->release(child);
    }
    col_free(schema->private_data);
}

typedef struct {
    Storage *storage;
    uint8_t *validity, *values;
    const void *buffers[];
} ArrayBuffers;

static void release_column(struct ArrowArray *array) {
    array->release = NULL;
    ArrayBuffers *state = array->private_data;
    col_free(state->validity);
    col_free(state->values);
    col_release(state->storage);
    col_free(state);
}

static void release_array(struct ArrowArray *array) {
    array->release = NULL;
    for (int64_t i = 0; i < array->n_children; ++i) {
        struct ArrowArray *child = array->children[i];
        if (child->release) child->release(child);
    }
    col_free(array->private_data);
}

static bool export_field(const Column *column, struct ArrowSchema *out) {
    size_t name_size = strlen(column->name) + 1;
    size_t format_size = column->kind == COL_DECIMAL128 ? 32 : 0;
    char *name = col_alloc(name_size + format_size);
    if (!name) return false;
    memcpy(name, column->name, name_size);
    const char *format = formats[column->kind];
    if (format_size) {
        snprintf(name + name_size, format_size, "d:%d,%d", column->precision, column->scale);
        format = name + name_size;
    }
    *out = (struct ArrowSchema){.format = format, .name = name,
        .flags = column->nullable ? ARROW_FLAG_NULLABLE : 0,
        .release = release_field, .private_data = name};
    return true;
}

// A C Data array can express a contiguous offset. An arbitrary row selection
// needs new slot/bit buffers. The variadic payload is always shared.
static int64_t gather(const Batch *batch, const Column *column, ArrayBuffers *state,
                      int64_t null_count) {
    int width = col_width(column->kind);
    int64_t bits = col_bytes_for_bits(batch->length);
    int64_t count = width ? batch->length : bits;
    if (!col_fits(count, width ? (size_t)width : 1)) return COL_SHAPE;
    state->validity = null_count ? col_alloc((size_t)bits) : NULL;
    state->values = col_alloc((size_t)count * (width ? (size_t)width : 1));
    if ((null_count && !state->validity) || (count && !state->values)) return COL_OOM;
    for (int64_t i = 0; i < batch->length; ++i) {
        int64_t row = col_row(batch, i) + column->offset;
        if (column->validity && !col_bit(column->validity, row)) continue;
        if (state->validity) col_set_bit(state->validity, i);
        if (width) {
            memcpy(state->values + i * width, column->values + row * width, (size_t)width);
        } else if (col_bit(column->values, row)) {
            col_set_bit(state->values, i);
        }
    }
    state->buffers[0] = state->validity;
    state->buffers[1] = state->values;
    return 0;
}

static int64_t export_column(const Batch *batch, const Column *column, struct ArrowArray *out) {
    bool view = column->kind >= COL_UTF8_VIEW;
    int64_t n_buffers = view ? column->n_variadic + 3 : 2;
    if (!col_fits(n_buffers, sizeof(void *))) return COL_SHAPE;
    ArrayBuffers *state = col_alloc(sizeof(*state) + (size_t)n_buffers * sizeof(void *));
    if (!state) return COL_OOM;
    state->storage = batch->storage;
    col_retain(state->storage);

    int64_t null_count = 0;
    if (column->validity) {
        for (int64_t i = 0; i < batch->length; ++i)
            null_count += !col_bit(column->validity, col_row(batch, i) + column->offset);
    }
    *out = (struct ArrowArray){.length = batch->length, .null_count = null_count,
        .offset = batch->selection ? 0 : batch->offset + column->offset,
        .n_buffers = n_buffers, .buffers = state->buffers, .release = release_column,
        .private_data = state};

    state->buffers[0] = null_count ? column->validity : NULL;
    state->buffers[1] = column->values;
    if (view) {
        for (int64_t i = 0; i < column->n_variadic; ++i)
            state->buffers[i + 2] = column->variadic[i];
        state->buffers[n_buffers - 1] = column->sizes;
    }
    return batch->selection ? gather(batch, column, state, null_count) : 0;
}

int64_t keel_col_export(int64_t handle, struct ArrowSchema *schema, struct ArrowArray *array) {
    if (!schema || !array || schema->release || array->release) return COL_ARROW;
    const Batch *batch = (const Batch *)(intptr_t)handle;
    int64_t n = batch->storage->n_columns;
    if (!col_fits(n, sizeof(struct ArrowSchema) + sizeof(void *)) ||
        !col_fits(n, sizeof(struct ArrowArray) + sizeof(void *))) return COL_SHAPE;
    struct ArrowSchema *fields = col_alloc((size_t)n * (sizeof(*fields) + sizeof(void *)));
    struct ArrowArray *columns = col_alloc((size_t)n * (sizeof(*columns) + sizeof(void *)) + sizeof(void *));
    if ((n && !fields) || !columns) {
        col_free(fields);
        col_free(columns);
        return COL_OOM;
    }
    *schema = (struct ArrowSchema){.format = "+s", .n_children = n,
        .children = fields ? (struct ArrowSchema **)(fields + n) : NULL,
        .release = release_schema, .private_data = fields};
    struct ArrowArray **children = (struct ArrowArray **)(columns + n);
    *array = (struct ArrowArray){.length = batch->length, .n_buffers = 1, .n_children = n,
        .buffers = (const void **)(children + n), .children = n ? children : NULL,
        .release = release_array, .private_data = columns};

    for (int64_t i = 0; i < n; ++i) {
        schema->children[i] = &fields[i];
        array->children[i] = &columns[i];
    }
    int64_t status = 0;
    for (int64_t i = 0; i < n; ++i) {
        const Column *column = &batch->storage->columns[i];
        if (!export_field(column, &fields[i])) {
            status = COL_OOM;
            break;
        }
        status = export_column(batch, column, &columns[i]);
        if (status) break;
    }
    if (status) {
        array->release(array);
        schema->release(schema);
    }
    return status;
}

// Actual child-table lengths and buffer capacities supplied by the caller.
typedef struct {
    const int64_t *next;
    int64_t remaining;
    int64_t schema_children_len, array_children_len;
} Bounds;

static bool address_ok(const void *address, int64_t count, size_t width, size_t align) {
    if (!col_fits(count, width)) return false;
    if (!address) return count == 0;
    uintptr_t p = (uintptr_t)address;
    size_t bytes = (size_t)count * width;
    return p % align == 0 && (!bytes || bytes - 1 <= UINTPTR_MAX - p);
}

static bool buffer_ok(const void *p, int64_t count, size_t width, size_t align,
                      const int64_t *sizes, int64_t index) {
    if (!address_ok(p, count, width, align)) return false;
    if (!sizes) return true;
    int64_t size = sizes[index];
    return address_ok(p, size, 1, align) && (uint64_t)size >= (uint64_t)count * width;
}

static bool array_layout(const struct ArrowArray *array) {
    return address_ok(array, 1, sizeof(*array), _Alignof(struct ArrowArray)) &&
        array->release && !array->dictionary && array->length >= 0 && array->offset >= 0 &&
        array->offset <= INT64_MAX - array->length && array->null_count >= -1 &&
        array->null_count <= array->length &&
        address_ok(array->buffers, array->n_buffers, sizeof(void *), _Alignof(void *)) &&
        address_ok(array->children, array->n_children, sizeof(void *), _Alignof(void *));
}

static bool schema_layout(const struct ArrowSchema *schema) {
    return address_ok(schema, 1, sizeof(*schema), _Alignof(struct ArrowSchema)) &&
        schema->release && !schema->dictionary && schema->format &&
        address_ok(schema->children, schema->n_children, sizeof(void *), _Alignof(void *));
}

static bool take_bounds(Bounds *bounds, int64_t count, const int64_t **sizes) {
    *sizes = NULL;
    if (!bounds) return true;
    if (count > bounds->remaining) return false;
    *sizes = bounds->next;
    bounds->next += count;
    bounds->remaining -= count;
    return true;
}

static bool read_i32(const char **text, int32_t *result) {
    const char *p = *text;
    bool negative = *p == '-';
    if (negative) ++p;
    if (*p < '0' || *p > '9') return false;
    int64_t value = 0;
    do {
        value = value * 10 + (*p++ - '0');
        if (value > (int64_t)INT32_MAX + negative) return false;
    } while (*p >= '0' && *p <= '9');
    *result = (int32_t)(negative ? -value : value);
    *text = p;
    return true;
}

static bool import_type(const char *format, Column *column) {
    if (format[0] == 'd' && format[1] == ':') {
        const char *value = format + 2;
        column->kind = COL_DECIMAL128;
        return read_i32(&value, &column->precision) && column->precision >= 1 &&
            column->precision <= 38 && *value++ == ',' && read_i32(&value, &column->scale) &&
            (!*value || !strcmp(value, ",128"));
    }
    for (int i = 0; i <= COL_BINARY_VIEW; ++i) {
        if (formats[i] && !strcmp(format, formats[i])) {
            column->kind = i;
            return true;
        }
    }
    return false;
}

static int64_t check_validity(const struct ArrowArray *array, const int64_t *sizes) {
    int64_t min = array->buffers[0] || array->null_count > 0
        ? col_bytes_for_bits(array->length + array->offset) : 0;
    return buffer_ok(array->buffers[0], min, 1, 1, sizes, 0) ? 0 : COL_BITMAP;
}

static int64_t import_column(Column *column, const struct ArrowSchema *schema,
                             const struct ArrowArray *array, int64_t parent_end, Bounds *bounds) {
    if (!schema_layout(schema) || !array_layout(array) || schema->n_children || array->n_children ||
        array->length < parent_end) return COL_ARROW;
    if (!import_type(schema->format, column)) return COL_TYPE;
    column->nullable = (schema->flags & ARROW_FLAG_NULLABLE) != 0;
    bool view = column->kind >= COL_UTF8_VIEW;
    const int64_t *sizes;
    if ((view ? array->n_buffers < 3 || array->n_buffers - 3 > INT32_MAX : array->n_buffers != 2) ||
        !take_bounds(bounds, array->n_buffers, &sizes)) return COL_ARROW;
    int64_t status = check_validity(array, sizes);
    if (status) return status;
    int64_t end = array->length + array->offset;
    int width = col_width(column->kind);
    size_t align = view ? _Alignof(View) : width ? _Alignof(int64_t) : 1;
    if (!buffer_ok(array->buffers[1], width ? end : col_bytes_for_bits(end),
                   width ? (size_t)width : 1, align, sizes, 1)) return COL_ARROW;
    column->offset = array->offset;
    column->validity = array->buffers[0];
    column->values = array->buffers[1];

    if (view) {
        column->n_variadic = array->n_buffers - 3;
        column->variadic = array->buffers + 2;
        column->sizes = array->buffers[array->n_buffers - 1];
        if (!buffer_ok(column->sizes, column->n_variadic, sizeof(int64_t), _Alignof(int64_t),
                       sizes, array->n_buffers - 1)) return COL_VIEW;
        for (int64_t i = 0; i < column->n_variadic; ++i)
            if (!buffer_ok(column->variadic[i], column->sizes[i], 1, 1, sizes, i + 2)) return COL_VIEW;
    }

    int64_t null_count = col_check(column, array->offset, array->length);
    if (null_count < 0) return null_count;
    if ((array->null_count >= 0 && array->null_count != null_count) ||
        (!column->nullable && null_count)) return COL_BITMAP;
    if (!null_count) column->validity = NULL;
    const char *name = schema->name ? schema->name : "";
    size_t len = strlen(name);
    if (!col_valid_utf8((const uint8_t *)name, len)) return COL_SCHEMA;
    column->name = col_copy_name(name, len);
    return column->name ? 0 : COL_OOM;
}

static void release_import(void *data) {
    struct ArrowArray *array = data;
    if (array->release) array->release(array);
    col_free(array);
}

static int64_t import_batch(struct ArrowSchema *schema, struct ArrowArray *array, Bounds *bounds) {
    if (!schema_layout(schema) || !array_layout(array) || strcmp(schema->format, "+s") ||
        schema->n_children != array->n_children || array->n_buffers != 1 ||
        !col_fits(array->n_children, sizeof(Column))) return COL_ARROW;
    const int64_t *sizes;
    if (!take_bounds(bounds, 1, &sizes)) return COL_ARROW;
    // Every supported child needs at least a validity and a values slot.
    if (bounds && (schema->n_children > bounds->schema_children_len ||
                   array->n_children > bounds->array_children_len ||
                   array->n_children > bounds->remaining / 2)) return COL_ARROW;
    int64_t status = check_validity(array, sizes);
    if (status) return status;
    if (array->null_count > 0) return COL_BITMAP;
    int64_t end = array->length + array->offset;
    if (array->buffers[0]) {
        for (int64_t i = array->offset; i < end; ++i)
            if (!col_bit(array->buffers[0], i)) return COL_BITMAP;
    }

    Batch *batch = col_new(array->length, array->n_children);
    if (!batch) return COL_OOM;
    Storage *storage = batch->storage;
    storage->foreign = col_alloc(sizeof(struct ArrowArray));
    if (!storage->foreign) {
        col_release(storage);
        col_free(batch);
        return COL_OOM;
    }
    storage->release_foreign = release_import;
    batch->offset = array->offset;
    for (int64_t i = 0; i < array->n_children; ++i) {
        if (bounds && bounds->remaining < 2) {
            status = COL_ARROW;
            break;
        }
        status = import_column(&storage->columns[i], schema->children[i], array->children[i], end, bounds);
        if (status) break;
    }
    if (!status && bounds && bounds->remaining) status = COL_ARROW;
    if (status) {
        col_release(storage);
        col_free(batch);
        return status;
    }

    // Move only after validation. The moved descriptor owns the foreign data.
    *(struct ArrowArray *)storage->foreign = *array;
    array->release = NULL;
    schema->release(schema);
    return (int64_t)(intptr_t)batch;
}

int64_t keel_col_import_trusted(struct ArrowSchema *schema, struct ArrowArray *array) {
    return import_batch(schema, array, NULL);
}

int64_t keel_col_import_checked(struct ArrowSchema *schema, struct ArrowArray *array,
                                const int64_t *sizes, int64_t n_sizes,
                                int64_t schema_children_len, int64_t array_children_len) {
    if (n_sizes < 1 || !address_ok(sizes, n_sizes, sizeof(int64_t), _Alignof(int64_t))) return COL_ARROW;
    Bounds bounds = {sizes, n_sizes, schema_children_len, array_children_len};
    return import_batch(schema, array, &bounds);
}

int64_t keel_col_import(struct ArrowSchema *schema, struct ArrowArray *array,
                        const int64_t *sizes, int64_t n_sizes,
                        int64_t schema_children_len, int64_t array_children_len) {
    return keel_col_import_checked(schema, array, sizes, n_sizes, schema_children_len, array_children_len);
}

typedef struct {
    struct ArrowSchema schema;
    struct ArrowArray array;
} ArrowPair;

int64_t keel_col_pair_create(void) {
    return (int64_t)(intptr_t)col_alloc(sizeof(ArrowPair));
}

struct ArrowSchema *keel_col_pair_schema(int64_t handle) {
    return &((ArrowPair *)(intptr_t)handle)->schema;
}

struct ArrowArray *keel_col_pair_array(int64_t handle) {
    return &((ArrowPair *)(intptr_t)handle)->array;
}

void keel_col_pair_destroy(int64_t handle) {
    ArrowPair *pair = (ArrowPair *)(intptr_t)handle;
    if (pair->schema.release) pair->schema.release(&pair->schema);
    if (pair->array.release) pair->array.release(&pair->array);
    col_free(pair);
}
