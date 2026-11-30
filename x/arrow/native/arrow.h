#ifndef KEEL_DATA_ARROW_H
#define KEEL_DATA_ARROW_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Minimal contract for Apache Arrow C Data interchange.
 *
 * This header deliberately contains no conversion functions. The Keel module
 * x.arrow defines the placeholder entry points; native import/export and
 * release implementations are deferred to a later wave. The ABI below is the
 * complete 1.0 ArrowSchema/ArrowArray layout and must not be extended.
 */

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

#define KEEL_ARROW_ABI_VERSION 1

#define KEEL_ARROW_FORMAT_BOOL "b"
#define KEEL_ARROW_FORMAT_INT64 "l"
#define KEEL_ARROW_FORMAT_FLOAT64 "g"
#define KEEL_ARROW_FORMAT_TIMESTAMP_NS "tsn:"
#define KEEL_ARROW_FORMAT_UTF8_VIEW "vu"
#define KEEL_ARROW_FORMAT_BINARY_VIEW "vz"
#define KEEL_ARROW_FORMAT_DECIMAL128_PREFIX "d:"
#define KEEL_ARROW_FORMAT_DECIMAL128_SUFFIX ",128"
#define KEEL_ARROW_FORMAT_STRUCT "+s"

#define KEEL_ARROW_VIEW_BYTES 16
#define KEEL_ARROW_VIEW_INLINE_BYTES 12

/*
 * Supported root shape:
 *   - format "+s", one root buffer, n_children == field count
 *   - each child has no children and no dictionary
 *   - fixed-width children have two buffers: validity and values
 *   - Utf8View/BinaryView children have validity, views, zero or more variadic
 *     buffers, and a trailing int64 variadic-size table
 *   - view slots use signed int32 length and, out of line, signed int32
 *     variadic-buffer-index and byte-offset fields; valid live slots require
 *     all three values in [0, INT32_MAX]
 *
 * Supported child formats: "b", "l", "g", "d:<precision>,<scale>[,128]",
 * "tsn:", "vu", and "vz". Other formats, dictionary arrays, metadata, and
 * chunked streams are unsupported by this contract.
 *
 * Null contract:
 *   - root null_count is zero on export; readers may accept -1 when every
 *     logical root row is valid
 *   - -1 means unknown; otherwise null_count must equal the number of zero
 *     (null) bits in the logical row range [offset, offset + length)
 *   - validity bits are LSB-first and one means valid
 *   - readers ignore unused high bits in the final bitmap byte
 *   - null_count == 0 permits a null validity buffer
 *   - a non-nullable field must have no nulls
 *
 * Ownership contract:
 *   - a descriptor is live only while release is non-null; when release is
 *     NULL, ignore the other fields; private_data is producer-defined and may
 *     be NULL
 *   - consumers release only a root descriptor whose ownership they hold;
 *     borrowed roots are never released, and children are never released
 *     independently of their root
 *   - a root release callback handles its children, is called exactly once,
 *     and must set release = NULL before freeing its owned private state
 *   - release must free the buffers, children, and private state it owns
 *   - a failed import leaves ownership with the caller
 *   - a successful export transfers each new root descriptor to the caller
 *   - borrowed buffers live only until the owning root is released
 *
 * This contract permits copying implementations. It makes no zero-copy,
 * allocation, throughput, or peak-memory claim.
 */

typedef struct KeelArrowBatchView {
    struct ArrowSchema *schema;
    struct ArrowArray *array;
} KeelArrowBatchView;

#if INTPTR_MAX == INT64_MAX
#if defined(__cplusplus)
static_assert(sizeof(struct ArrowSchema) == 72, "ArrowSchema ABI size");
static_assert(sizeof(struct ArrowArray) == 80, "ArrowArray ABI size");
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct ArrowSchema) == 72, "ArrowSchema ABI size");
_Static_assert(sizeof(struct ArrowArray) == 80, "ArrowArray ABI size");
#endif
#endif

#ifdef __cplusplus
}
#endif

#endif
