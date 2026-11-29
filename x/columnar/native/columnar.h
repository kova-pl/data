#ifndef KEEL_COLUMNAR_INTERNAL_H
#define KEEL_COLUMNAR_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdint.h>

enum ColError {
    COL_OOM = -1,
    COL_SHAPE = -2,
    COL_BITMAP = -3,
    COL_VIEW = -4,
    COL_BOUNDS = -5,
    COL_SCHEMA = -6,
    COL_ARROW = -7,
    COL_TYPE = -8,
};

enum ColKind {
    COL_BOOL, COL_INT64, COL_FLOAT64, COL_DECIMAL128, COL_TIMESTAMP_NS,
    COL_UTF8_VIEW, COL_BINARY_VIEW,
};

typedef struct {
    uint32_t len;
    union {
        uint8_t bytes[12];
        struct {
            uint8_t prefix[4];
            uint32_t index;
            uint32_t offset;
        } ref;
    } data;
} View;

_Static_assert(sizeof(View) == 16 && offsetof(View, data.ref.offset) == 12,
               "Arrow binary view layout");

typedef struct {
    char *name;
    int32_t kind, precision, scale;
    bool nullable;
    int64_t offset, n_variadic;
    const uint8_t *validity, *values;
    const void **variadic;
    const int64_t *sizes;
} Column;

typedef struct {
    atomic_size_t refs;
    int64_t n_columns;
    void *foreign;
    void (*release_foreign)(void *);
    Column columns[];
} Storage;

typedef struct {
    atomic_size_t refs;
    int64_t rows[];
} Selection;

typedef struct {
    Storage *storage;
    Selection *selection;
    int64_t offset, length;
} Batch;

void *col_alloc(size_t size);
void col_free(const void *ptr);
int64_t col_bytes_for_bits(int64_t length);
int col_width(int kind);
bool col_fits(int64_t count, size_t width);
int64_t col_row(const Batch *batch, int64_t row);
Batch *col_new(int64_t rows, int64_t columns);
void col_retain(Storage *storage);
void col_release(Storage *storage);
char *col_copy_name(const char *name, size_t len);
bool col_valid_utf8(const uint8_t *data, size_t len);
int64_t col_check(const Column *column, int64_t offset, int64_t length);
const uint8_t *col_view(const Column *column, const View *view);

static inline bool col_bit(const uint8_t *bits, int64_t row) {
    return (bits[row / 8] >> (row % 8)) & 1u;
}

static inline void col_set_bit(uint8_t *bits, int64_t row) {
    bits[row / 8] |= (uint8_t)(1u << (row % 8));
}

#endif
