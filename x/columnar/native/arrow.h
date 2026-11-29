#ifndef KEEL_COLUMNAR_ARROW_H
#define KEEL_COLUMNAR_ARROW_H

#include <stdint.h>

#ifndef ARROW_C_DATA_INTERFACE
#define ARROW_C_DATA_INTERFACE

#define ARROW_FLAG_DICTIONARY_ORDERED 1
#define ARROW_FLAG_NULLABLE 2
#define ARROW_FLAG_MAP_KEYS_SORTED 4

struct ArrowSchema {
    const char *format;
    const char *name;
    const char *metadata;
    int64_t flags;
    int64_t n_children;
    struct ArrowSchema **children;
    struct ArrowSchema *dictionary;
    void (*release)(struct ArrowSchema *);
    void *private_data;
};

struct ArrowArray {
    int64_t length;
    int64_t null_count;
    int64_t offset;
    int64_t n_buffers;
    int64_t n_children;
    const void **buffers;
    struct ArrowArray **children;
    struct ArrowArray *dictionary;
    void (*release)(struct ArrowArray *);
    void *private_data;
};
#endif

int64_t keel_col_export(int64_t batch, struct ArrowSchema *schema, struct ArrowArray *array);
// Both validated imports take the actual byte capacity of each buffer in
// order, starting with the root. A NULL buffer has capacity zero. Supply the
// actual slot counts of the root schema and array child tables independently.
int64_t keel_col_import(struct ArrowSchema *schema, struct ArrowArray *array,
                        const int64_t *sizes, int64_t n_sizes,
                        int64_t schema_children_len, int64_t array_children_len);
int64_t keel_col_import_checked(struct ArrowSchema *schema, struct ArrowArray *array,
                                const int64_t *sizes, int64_t n_sizes,
                                int64_t schema_children_len, int64_t array_children_len);
// For producers that guarantee readable tables and buffers of the declared sizes.
int64_t keel_col_import_trusted(struct ArrowSchema *schema, struct ArrowArray *array);

#endif
