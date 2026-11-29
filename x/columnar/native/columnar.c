#include "columnar.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

// Use the same allocation accounting and failure injection as Keel's owned
// buffers. The header preserves malloc's alignment for the Arrow data.
extern bool keel_rt_audit_allow_alloc(void);
extern void keel_rt_audit_resize(size_t old_size, size_t new_size);

typedef union {
    max_align_t align;
    size_t size;
} Allocation;

void *col_alloc(size_t size) {
    if (!size || size > SIZE_MAX - sizeof(Allocation) || !keel_rt_audit_allow_alloc())
        return NULL;
    Allocation *p = calloc(1, sizeof(*p) + size);
    if (!p) return NULL;
    p->size = sizeof(*p) + size;
    keel_rt_audit_resize(0, p->size);
    return p + 1;
}

void col_free(const void *ptr) {
    if (!ptr) return;
    Allocation *p = (Allocation *)ptr - 1;
    keel_rt_audit_resize(p->size, 0);
    free(p);
}

bool col_fits(int64_t count, size_t width) {
    return count >= 0 && (uint64_t)count <= (size_t)PTRDIFF_MAX / width;
}

int64_t col_bytes_for_bits(int64_t length) {
    return length / 8 + (length % 8 != 0);
}

int col_width(int kind) {
    switch (kind) {
    case COL_BOOL: return 0;
    case COL_DECIMAL128:
    case COL_UTF8_VIEW:
    case COL_BINARY_VIEW: return 16;
    default: return 8;
    }
}

Batch *col_new(int64_t rows, int64_t columns) {
    if (rows < 0 || !col_fits(columns, sizeof(Column))) return NULL;
    Storage *storage = col_alloc(sizeof(*storage) + (size_t)columns * sizeof(Column));
    if (!storage) return NULL;
    Batch *batch = col_alloc(sizeof(*batch));
    if (!batch) {
        col_free(storage);
        return NULL;
    }
    atomic_init(&storage->refs, 1);
    storage->n_columns = columns;
    *batch = (Batch){.storage = storage, .length = rows};
    return batch;
}

void col_retain(Storage *storage) {
    atomic_fetch_add_explicit(&storage->refs, 1, memory_order_relaxed);
}

void col_release(Storage *storage) {
    if (atomic_fetch_sub_explicit(&storage->refs, 1, memory_order_acq_rel) != 1) return;
    for (int64_t i = 0; i < storage->n_columns; ++i) {
        Column *column = &storage->columns[i];
        col_free(column->name);
        if (storage->release_foreign) continue;
        for (int64_t j = 0; j < column->n_variadic; ++j) col_free(column->variadic[j]);
        col_free(column->variadic);
        col_free(column->sizes);
        col_free(column->values);
        col_free(column->validity);
    }
    if (storage->release_foreign) storage->release_foreign(storage->foreign);
    col_free(storage);
}

bool col_valid_utf8(const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len;) {
        unsigned lead = data[i++];
        if (lead < 0x80) continue;
        if (lead < 0xc2 || lead > 0xf4) return false;
        unsigned tail = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
        if (tail > len - i) return false;
        unsigned next = data[i];
        if ((lead == 0xe0 && next < 0xa0) || (lead == 0xed && next >= 0xa0) ||
            (lead == 0xf0 && next < 0x90) || (lead == 0xf4 && next >= 0x90))
            return false;
        while (tail--) if ((data[i++] & 0xc0) != 0x80) return false;
    }
    return true;
}

char *col_copy_name(const char *name, size_t len) {
    char *copy = col_alloc(len + 1);
    if (copy && len) memcpy(copy, name, len);
    return copy;
}

const uint8_t *col_view(const Column *column, const View *view) {
    if (view->len <= 12) return view->data.bytes;
    return (const uint8_t *)column->variadic[view->data.ref.index] + view->data.ref.offset;
}

// Validate only live slots. Arrow permits arbitrary data in null slots.
int64_t col_check(const Column *column, int64_t offset, int64_t length) {
    if (!column->validity && column->kind < COL_UTF8_VIEW) return 0;
    int64_t null_count = 0;
    for (int64_t row = offset; row < offset + length; ++row) {
        if (column->validity && !col_bit(column->validity, row)) {
            ++null_count;
            continue;
        }
        if (column->kind < COL_UTF8_VIEW) continue;
        // Use memcpy because external C producers can define their own view type.
        View view;
        memcpy(&view, column->values + row * sizeof(View), sizeof(View));
        if (view.len > INT32_MAX) return COL_VIEW;
        if (view.len > 12) {
            uint32_t index = view.data.ref.index;
            uint32_t start = view.data.ref.offset;
            if (index > INT32_MAX || index >= (uint64_t)column->n_variadic ||
                start > INT32_MAX || (int64_t)start + view.len > column->sizes[index])
                return COL_VIEW;
        } else {
            for (uint32_t j = view.len; j < 12; ++j)
                if (view.data.bytes[j]) return COL_VIEW;
        }
        const uint8_t *bytes = col_view(column, &view);
        if (view.len > 12 && memcmp(bytes, view.data.ref.prefix, 4)) return COL_VIEW;
        if (column->kind == COL_UTF8_VIEW && !col_valid_utf8(bytes, view.len)) return COL_VIEW;
    }
    return null_count;
}

int64_t col_row(const Batch *batch, int64_t row) {
    int64_t index = batch->offset + row;
    return batch->selection ? batch->selection->rows[index] : index;
}

int64_t keel_col_create(int64_t rows, int64_t columns) {
    if (rows < 0 || !col_fits(columns, sizeof(Column))) return COL_SHAPE;
    Batch *batch = col_new(rows, columns);
    return batch ? (int64_t)(intptr_t)batch : COL_OOM;
}

void keel_col_destroy(int64_t handle) {
    Batch *batch = (Batch *)(intptr_t)handle;
    if (batch->selection &&
        atomic_fetch_sub_explicit(&batch->selection->refs, 1, memory_order_acq_rel) == 1)
        col_free(batch->selection);
    col_release(batch->storage);
    col_free(batch);
}

int64_t keel_col_setup(int64_t handle, int64_t index, int32_t kind, int32_t nullable,
                       int32_t precision, int32_t scale, const char *name, int64_t name_len,
                       const uint8_t *bitmap, int64_t bitmap_len, int64_t variadic) {
    Batch *batch = (Batch *)(intptr_t)handle;
    Column *column = &batch->storage->columns[index];
    if (!col_fits(name_len, 1) || (name_len &&
        (memchr(name, 0, (size_t)name_len) || !col_valid_utf8((const uint8_t *)name, (size_t)name_len))))
        return COL_SCHEMA;
    if (kind == COL_DECIMAL128 && (precision < 1 || precision > 38)) return COL_SCHEMA;
    if (bitmap_len && bitmap_len != col_bytes_for_bits(batch->length)) return COL_BITMAP;
    if (bitmap_len) {
        int64_t i = 0;
        while (i < bitmap_len - 1 && bitmap[i] == UINT8_MAX) ++i;
        unsigned remainder = (unsigned)(batch->length % 8);
        unsigned mask = remainder ? (1u << remainder) - 1 : UINT8_MAX;
        bool all_valid = i == bitmap_len - 1 && (bitmap[i] & mask) == mask;
        if (all_valid) bitmap_len = 0;
        else if (!nullable) return COL_BITMAP;
    }
    int width = col_width(kind);
    int64_t items = width ? batch->length : col_bytes_for_bits(batch->length);
    if (!col_fits(items, width ? (size_t)width : 1) || variadic > INT32_MAX ||
        !col_fits(variadic, sizeof(void *)) || !col_fits(variadic, sizeof(int64_t))) return COL_SHAPE;

    *column = (Column){.kind = kind, .nullable = nullable != 0, .precision = precision, .scale = scale};
    column->name = col_copy_name(name, (size_t)name_len);
    column->validity = col_alloc((size_t)bitmap_len);
    column->values = col_alloc((size_t)items * (width ? (size_t)width : 1));
    column->variadic = col_alloc((size_t)variadic * sizeof(void *));
    column->sizes = col_alloc((size_t)variadic * sizeof(int64_t));
    if (!column->name || (bitmap_len && !column->validity) || (items && !column->values) ||
        (variadic && (!column->variadic || !column->sizes))) return COL_OOM;
    if (bitmap_len) memcpy((void *)column->validity, bitmap, (size_t)bitmap_len);
    column->n_variadic = variadic;
    return 0;
}

int64_t keel_col_setup_variadic(int64_t handle, int64_t index, int64_t buffer, const uint8_t *source, int64_t len) {
    Batch *batch = (Batch *)(intptr_t)handle;
    Column *column = &batch->storage->columns[index];
    if (!col_fits(len, 1)) return COL_SHAPE;
    void *data = col_alloc((size_t)len);
    if (len && !data) return COL_OOM;
    if (len) memcpy(data, source, (size_t)len);
    column->variadic[buffer] = data;
    ((int64_t *)column->sizes)[buffer] = len;
    return 0;
}

int64_t keel_col_finish(int64_t handle, int64_t index) {
    Batch *batch = (Batch *)(intptr_t)handle;
    Column *column = &batch->storage->columns[index];
    int64_t null_count = col_check(column, 0, batch->length);
    if (null_count < 0) return null_count;
    return 0;
}

int64_t keel_col_slice(int64_t handle, int64_t start, int64_t length) {
    Batch *batch = (Batch *)(intptr_t)handle;
    Batch *slice = col_alloc(sizeof(*slice));
    if (!slice) return COL_OOM;
    *slice = (Batch){batch->storage, batch->selection, batch->offset + start, length};
    col_retain(slice->storage);
    if (slice->selection) atomic_fetch_add_explicit(&slice->selection->refs, 1, memory_order_relaxed);
    return (int64_t)(intptr_t)slice;
}

int64_t keel_col_select(int64_t handle, int64_t length) {
    Batch *batch = (Batch *)(intptr_t)handle;
    if (!col_fits(length, sizeof(int64_t))) return COL_SHAPE;
    Batch *out = col_alloc(sizeof(*out));
    if (!out) return COL_OOM;
    Selection *selection = col_alloc(sizeof(*selection) + (size_t)length * sizeof(int64_t));
    if (!selection) {
        col_free(out);
        return COL_OOM;
    }
    atomic_init(&selection->refs, 1);
    *out = (Batch){batch->storage, selection, 0, length};
    col_retain(out->storage);
    return (int64_t)(intptr_t)out;
}

void keel_col_select_row(int64_t source, int64_t row, int64_t target, int64_t index) {
    Batch *out = (Batch *)(intptr_t)target;
    out->selection->rows[index] = col_row((const Batch *)(intptr_t)source, row);
}

void keel_col_finish_selection(int64_t handle) {
    Batch *batch = (Batch *)(intptr_t)handle;
    if (!batch->length) {
        col_free(batch->selection);
        batch->selection = NULL;
        return;
    }
    const int64_t *rows = batch->selection->rows;
    for (int64_t i = 1; i < batch->length; ++i)
        if (rows[i] - rows[i - 1] != 1) return;
    batch->offset = rows[0];
    col_free(batch->selection);
    batch->selection = NULL;
}

int64_t keel_col_rows(int64_t handle) {
    const Batch *batch = (const Batch *)(intptr_t)handle;
    return batch->length;
}

int64_t keel_col_count(int64_t handle) {
    const Batch *batch = (const Batch *)(intptr_t)handle;
    return batch->storage->n_columns;
}

const char *keel_col_name(int64_t handle, int64_t index) {
    const Batch *batch = (const Batch *)(intptr_t)handle;
    return batch->storage->columns[index].name;
}

int32_t keel_col_property(int64_t handle, int64_t index, int32_t property) {
    const Batch *batch = (const Batch *)(intptr_t)handle;
    const Column *column = &batch->storage->columns[index];
    switch (property) {
    case 0: return column->kind;
    case 1: return column->nullable;
    case 2: return column->precision;
    default: return column->scale;
    }
}

int64_t keel_col_buffer(int64_t handle, int64_t index, int32_t buffer) {
    const Batch *batch = (const Batch *)(intptr_t)handle;
    const Column *column = &batch->storage->columns[index];
    return (int64_t)(intptr_t)(buffer ? column->values : column->validity);
}

int64_t keel_col_cell(int64_t handle, int64_t index, int64_t row) {
    const Batch *batch = (const Batch *)(intptr_t)handle;
    if (row < 0 || row >= batch->length) return -1;
    const Column *column = &batch->storage->columns[index];
    int64_t physical = col_row(batch, row) + column->offset;
    return !column->validity || col_bit(column->validity, physical) ? physical : -1;
}

int64_t keel_col_view_address(int64_t handle, int64_t index, int64_t physical) {
    const Batch *batch = (const Batch *)(intptr_t)handle;
    const Column *column = &batch->storage->columns[index];
    const uint8_t *slot = column->values + physical * sizeof(View);
    View view;
    memcpy(&view, slot, sizeof(View));
    return (int64_t)(intptr_t)(view.len <= 12 ? slot + offsetof(View, data) : col_view(column, &view));
}

int32_t keel_col_little_endian(void) {
    const uint16_t one = 1;
    return *(const uint8_t *)&one;
}

uint8_t *keel_col_null(void) {
    return NULL;
}
