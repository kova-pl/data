#include "../../columnar/native/arrow.h"

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern bool keel_rt_audit_allow_alloc(void);
extern void keel_rt_audit_resize(size_t old_size, size_t new_size);

enum { COPY_OOM = -1, COPY_INVALID = -2, COPY_LIMIT = -3, COPY_BUSY = -4 };
enum Kind { BOOL, INT64, FLOAT64, DECIMAL128, TIMESTAMP_NS, UTF8, BINARY };
enum { MAX_FIELD = 16 * 1024 * 1024, MAX_COLUMNS = INT16_MAX };

static const uint8_t signature[] = {'P','G','C','O','P','Y','\n',255,'\r','\n',0};
static const char *const formats[] = {"b", "l", "g", NULL, "tsn:", "vu", "vz"};
static const size_t widths[] = {0, 8, 8, 16, 8, 16, 16};
static const int64_t pg_epoch_us = INT64_C(946684800000000);

typedef unsigned __int128 UInt128;
typedef __int128 Int128;

typedef struct {
    uint64_t lo;
    int64_t hi;
} Decimal128;

typedef struct {
    uint32_t len;
    union {
        uint8_t bytes[12];
        struct {
            uint8_t prefix[4];
            uint32_t index, offset;
        } ref;
    } data;
} View;

_Static_assert(sizeof(View) == 16 && sizeof(Decimal128) == 16, "Arrow slot layout");

typedef struct {
    uint8_t *data;
    size_t len, cap;
} Buffer;

static void *resize(void *ptr, size_t old, size_t size) {
    if (!keel_rt_audit_allow_alloc()) return NULL;
    void *next = realloc(ptr, size);
    if (next) keel_rt_audit_resize(old, size);
    return next;
}

static void release(void *ptr, size_t size) {
    if (ptr) keel_rt_audit_resize(size, 0);
    free(ptr);
}

static bool reserve(Buffer *buffer, size_t needed) {
    if (needed <= buffer->cap) return true;
    size_t cap = buffer->cap ? buffer->cap * 2 : 64;
    if (cap < needed) cap = needed;
    uint8_t *next = resize(buffer->data, buffer->cap, cap);
    if (!next) return false;
    buffer->data = next;
    buffer->cap = cap;
    return true;
}

static uint16_t be16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] << 8 | p[1]);
}

static uint32_t be32(const uint8_t *p) {
    return (uint32_t)be16(p) << 16 | be16(p + 2);
}

static uint64_t be64(const uint8_t *p) {
    return (uint64_t)be32(p) << 32 | be32(p + 4);
}

static size_t bit_bytes(size_t count) {
    return (count + 7) / 8;
}

static void set_bit(uint8_t *data, size_t row, bool value) {
    uint8_t mask = (uint8_t)(1u << (row % 8));
    if (value) data[row / 8] |= mask;
    else data[row / 8] &= (uint8_t)~mask;
}

static UInt128 coefficient_limit(int32_t precision) {
    UInt128 limit = 1;
    for (int32_t i = 0; i < precision; ++i) limit *= 10;
    return limit - 1;
}

// PostgreSQL numeric stores base-10000 digits with a signed group weight.
static bool decode_numeric(const uint8_t *p, size_t len, int32_t scale,
                           UInt128 limit, Decimal128 *value) {
    if (len < 8) return false;
    size_t count = be16(p);
    int16_t weight = (int16_t)be16(p + 2);
    uint16_t sign = be16(p + 4);
    if (len != 8 + count * 2 || (sign != 0 && sign != 0x4000) || be16(p + 6) > 16383)
        return false;
    const uint8_t *digits = p + 8;
    size_t first = count, last = 0;
    for (size_t i = 0; i < count; ++i) {
        uint16_t digit = be16(digits + i * 2);
        if (digit >= 10000) return false;
        if (!digit) continue;
        if (first == count) first = i;
        last = i;
    }
    UInt128 magnitude = 0;
    if (first != count) {
        int64_t shift = (int64_t)scale + 4 * ((int64_t)weight - (int64_t)last);
        if (shift < -3 || shift > 37) return false;
        unsigned divisor = shift == -3 ? 1000 : shift == -2 ? 100 : shift == -1 ? 10 : 1;
        for (size_t i = first; i <= last; ++i) {
            unsigned digit = be16(digits + i * 2);
            unsigned radix = 10000;
            if (i == last && divisor != 1) {
                if (digit % divisor) return false;
                digit /= divisor;
                radix /= divisor;
            }
            if (digit > limit || magnitude > (limit - digit) / radix) return false;
            magnitude = magnitude * radix + digit;
        }
        while (shift-- > 0) {
            if (magnitude > limit / 10) return false;
            magnitude *= 10;
        }
    }
    UInt128 raw = sign ? -magnitude : magnitude;
    *value = (Decimal128){(uint64_t)raw, (int64_t)(raw >> 64)};
    return true;
}

typedef struct {
    enum Kind kind;
    int32_t scale;
    UInt128 limit;
    char *name;
    char decimal_format[32];
    int64_t nulls, payload_size;
    Buffer values, validity, payload;
    const void *buffers[4];
    struct ArrowSchema schema;
    struct ArrowArray array;
} Field;

typedef struct {
    atomic_uint refs;
    size_t count, capacity, rows;
    struct ArrowSchema **schemas;
    struct ArrowArray **arrays;
    const void *root_buffer;
    struct ArrowSchema schema;
    struct ArrowArray array;
    Field fields[];
} Arena;

static void drop_arena(Arena *arena) {
    if (!arena || atomic_fetch_sub_explicit(&arena->refs, 1, memory_order_acq_rel) != 1) return;
    for (size_t i = 0; i < arena->count; ++i) {
        Field *field = &arena->fields[i];
        release(field->values.data, field->values.cap);
        release(field->validity.data, field->validity.cap);
        release(field->payload.data, field->payload.cap);
        if (field->name) release(field->name, strlen(field->name) + 1);
    }
    release(arena->schemas, arena->count * sizeof(*arena->schemas));
    release(arena->arrays, arena->count * sizeof(*arena->arrays));
    release(arena, sizeof(*arena) + arena->count * sizeof(Field));
}

static Arena *new_arena(size_t count, size_t capacity) {
    size_t size = sizeof(Arena) + count * sizeof(Field);
    Arena *arena = resize(NULL, 0, size);
    if (!arena) return NULL;
    memset(arena, 0, size);
    atomic_init(&arena->refs, 1);
    arena->count = count;
    arena->capacity = capacity;
    if (count) {
        arena->schemas = resize(NULL, 0, count * sizeof(*arena->schemas));
        arena->arrays = resize(NULL, 0, count * sizeof(*arena->arrays));
        if (!arena->schemas || !arena->arrays) {
            drop_arena(arena);
            return NULL;
        }
    }
    return arena;
}

enum Phase { HEADER, EXTENSION, TUPLE, LENGTH, FIELD, TRAILER };

typedef struct {
    Arena *arenas[2];
    Arena *active;
    size_t count, column, needed, carried;
    unsigned next;
    enum Phase phase;
    Buffer scratch;
    uint8_t small[32];
} Decoder;

void keel_pg_copy_decoder_destroy(Decoder *decoder) {
    if (!decoder) return;
    drop_arena(decoder->arenas[0]);
    drop_arena(decoder->arenas[1]);
    release(decoder->scratch.data, decoder->scratch.cap);
    release(decoder, sizeof(*decoder));
}

Decoder *keel_pg_copy_decoder_new(int64_t count, int64_t capacity) {
    Decoder *decoder = resize(NULL, 0, sizeof(*decoder));
    if (!decoder) return NULL;
    *decoder = (Decoder){.count = (size_t)count, .needed = 19};
    decoder->arenas[0] = new_arena((size_t)count, (size_t)capacity);
    decoder->arenas[1] = new_arena((size_t)count, (size_t)capacity);
    if (!decoder->arenas[0] || !decoder->arenas[1]) {
        keel_pg_copy_decoder_destroy(decoder);
        return NULL;
    }
    return decoder;
}

int64_t keel_pg_copy_decoder_field(Decoder *decoder, int64_t index, int32_t kind,
                                  int32_t nullable, int32_t precision, int32_t scale,
                                  const char *name, int64_t len) {
    if (len < 0 || memchr(name, 0, (size_t)len) ||
        (kind == DECIMAL128 && (precision < 1 || precision > 38))) return COPY_INVALID;
    for (unsigned i = 0; i < 2; ++i) {
        Arena *arena = decoder->arenas[i];
        Field *field = &arena->fields[index];
        field->name = resize(NULL, 0, (size_t)len + 1);
        if (!field->name) return COPY_OOM;
        memcpy(field->name, name, (size_t)len);
        field->name[len] = '\0';
        field->kind = (enum Kind)kind;
        field->scale = scale;
        field->schema = (struct ArrowSchema){
            .name = field->name, .format = formats[kind],
            .flags = nullable ? ARROW_FLAG_NULLABLE : 0,
        };
        if (kind == DECIMAL128) {
            snprintf(field->decimal_format, sizeof(field->decimal_format), "d:%d,%d", precision, scale);
            field->schema.format = field->decimal_format;
            field->limit = coefficient_limit(precision);
        }
        arena->schemas[index] = &field->schema;
        arena->arrays[index] = &field->array;
    }
    return 0;
}

static int begin_batch(Decoder *decoder) {
    Arena *arena = decoder->arenas[decoder->next];
    if (atomic_load_explicit(&arena->refs, memory_order_acquire) != 1) {
        arena = decoder->arenas[decoder->next ^ 1];
        if (atomic_load_explicit(&arena->refs, memory_order_acquire) != 1) return COPY_BUSY;
        decoder->next ^= 1;
    }
    decoder->next ^= 1;
    decoder->active = arena;
    arena->rows = 0;
    for (size_t i = 0; i < arena->count; ++i) {
        Field *field = &arena->fields[i];
        size_t size = field->kind == BOOL ? bit_bytes(arena->capacity) :
            arena->capacity * widths[field->kind];
        bool fresh = !field->values.data;
        if (!reserve(&field->values, size)) return COPY_OOM;
        if (fresh && field->kind == BOOL) memset(field->values.data, 0, size);
        field->nulls = 0;
        field->payload.len = 0;
    }
    return 0;
}

static int write_null(Arena *arena, Field *field) {
    if (!(field->schema.flags & ARROW_FLAG_NULLABLE)) return COPY_INVALID;
    if (!field->nulls) {
        size_t bytes = bit_bytes(arena->capacity);
        if (!reserve(&field->validity, bytes)) return COPY_OOM;
        memset(field->validity.data, 0xff, bytes);
    }
    set_bit(field->validity.data, arena->rows, false);
    if (field->kind == BOOL) set_bit(field->values.data, arena->rows, false);
    else memset(field->values.data + arena->rows * widths[field->kind], 0, widths[field->kind]);
    ++field->nulls;
    return 0;
}

static int write_view(Field *field, uint8_t *slot, const uint8_t *p, size_t len) {
    if (field->kind == UTF8 && len && memchr(p, 0, len)) return COPY_INVALID;
    View view = {.len = (uint32_t)len};
    if (len <= sizeof(view.data.bytes)) {
        if (len) memcpy(view.data.bytes, p, len);
    } else {
        Buffer *payload = &field->payload;
        if (len > INT32_MAX - payload->len) return COPY_LIMIT;
        if (!reserve(payload, payload->len + len)) return COPY_OOM;
        memcpy(payload->data + payload->len, p, len);
        memcpy(view.data.ref.prefix, p, sizeof(view.data.ref.prefix));
        view.data.ref.offset = (uint32_t)payload->len;
        payload->len += len;
    }
    memcpy(slot, &view, sizeof(view));
    return 0;
}

static int write_value(Arena *arena, Field *field, const uint8_t *p, size_t len) {
    uint8_t *slot = field->values.data + arena->rows * widths[field->kind];
    switch (field->kind) {
    case BOOL:
        if (p[0] > 1) return COPY_INVALID;
        set_bit(slot, arena->rows, p[0] != 0);
        return 0;
    case INT64:
    case FLOAT64: {
        uint64_t bits = be64(p);
        memcpy(slot, &bits, sizeof(bits));
        return 0;
    }
    case DECIMAL128: {
        Decimal128 value;
        if (!decode_numeric(p, len, field->scale, field->limit, &value)) return COPY_INVALID;
        memcpy(slot, &value, sizeof(value));
        return 0;
    }
    case TIMESTAMP_NS: {
        Int128 ns = ((Int128)(int64_t)be64(p) + pg_epoch_us) * 1000;
        if (ns < INT64_MIN || ns > INT64_MAX) return COPY_INVALID;
        int64_t value = (int64_t)ns;
        memcpy(slot, &value, sizeof(value));
        return 0;
    }
    case UTF8:
    case BINARY:
        return write_view(field, slot, p, len);
    }
    return COPY_INVALID;
}

static void next_field(Decoder *decoder) {
    if (++decoder->column == decoder->count) {
        ++decoder->active->rows;
        decoder->phase = TUPLE;
        decoder->needed = 2;
    } else {
        decoder->phase = LENGTH;
        decoder->needed = 4;
    }
}

static int consume(Decoder *decoder, const uint8_t *p) {
    Arena *arena = decoder->active;
    size_t len = decoder->needed;
    switch (decoder->phase) {
    case HEADER:
        if (memcmp(p, signature, sizeof(signature)) || (be32(p + 11) >> 16) ||
            be32(p + 15) > INT32_MAX) return COPY_INVALID;
        decoder->needed = be32(p + 15);
        decoder->phase = decoder->needed ? EXTENSION : TUPLE;
        if (!decoder->needed) decoder->needed = 2;
        return 0;
    case TUPLE: {
        uint16_t count = be16(p);
        if (count == UINT16_MAX) {
            decoder->phase = TRAILER;
            return 0;
        }
        if (count != decoder->count) return COPY_INVALID;
        if (!arena) {
            int status = begin_batch(decoder);
            if (status) return status;
        }
        decoder->column = 0;
        if (!count) ++decoder->active->rows;
        else {
            decoder->phase = LENGTH;
            decoder->needed = 4;
        }
        return 0;
    }
    case LENGTH: {
        Field *field = &arena->fields[decoder->column];
        int32_t size = (int32_t)be32(p);
        if (size == -1) {
            int status = write_null(arena, field);
            if (!status) next_field(decoder);
            return status;
        }
        if (size < 0) return COPY_INVALID;
        if (size > MAX_FIELD) return COPY_LIMIT;
        if ((field->kind == BOOL && size != 1) ||
            ((field->kind == INT64 || field->kind == FLOAT64 || field->kind == TIMESTAMP_NS) && size != 8) ||
            (field->kind == DECIMAL128 && (size < 8 || size > 8 + 2 * UINT16_MAX)))
            return COPY_INVALID;
        decoder->phase = FIELD;
        decoder->needed = (size_t)size;
        if (size) return 0;
        int status = write_value(arena, field, p, 0);
        if (!status) next_field(decoder);
        return status;
    }
    case FIELD: {
        int status = write_value(arena, &arena->fields[decoder->column], p, len);
        if (!status) next_field(decoder);
        return status;
    }
    default:
        return COPY_INVALID;
    }
}

// Read complete fields directly from the socket chunk. Only pieces split by
// the wire need staging storage, and extension bytes are skipped in place.
int64_t keel_pg_copy_decoder_feed(Decoder *decoder, const uint8_t *bytes, int64_t offset,
                                  int64_t size) {
    const uint8_t *p = bytes + offset;
    size_t left = (size_t)size;
    while (left) {
        if (decoder->active && decoder->active->rows == decoder->active->capacity) break;
        if (decoder->phase == TRAILER) return COPY_INVALID;
        size_t needed = decoder->needed - decoder->carried;
        size_t count = left < needed ? left : needed;
        if (decoder->phase == EXTENSION) {
            decoder->needed -= count;
            if (!decoder->needed) {
                decoder->phase = TUPLE;
                decoder->needed = 2;
            }
        } else if (!decoder->carried && count == decoder->needed) {
            int status = consume(decoder, p);
            if (status) return status;
        } else {
            uint8_t *scratch = decoder->small;
            if (decoder->needed > sizeof(decoder->small)) {
                if (!reserve(&decoder->scratch, decoder->needed)) return COPY_OOM;
                scratch = decoder->scratch.data;
            }
            memcpy(scratch + decoder->carried, p, count);
            decoder->carried += count;
            if (decoder->carried == decoder->needed) {
                decoder->carried = 0;
                int status = consume(decoder, scratch);
                if (status) return status;
            }
        }
        p += count;
        left -= count;
    }
    return size - (int64_t)left;
}

int32_t keel_pg_copy_decoder_ready(Decoder *decoder) {
    Arena *arena = decoder->active;
    return arena && arena->rows == arena->capacity;
}

int32_t keel_pg_copy_decoder_finished(Decoder *decoder) {
    return decoder->phase == TRAILER;
}

static void schema_release(struct ArrowSchema *schema) { schema->release = NULL; }
static void child_release(struct ArrowArray *array) { array->release = NULL; }
static void arena_release(struct ArrowArray *array) {
    array->release = NULL;
    drop_arena(array->private_data);
}

int32_t keel_pg_copy_decoder_publish(Decoder *decoder, struct ArrowSchema *schema,
                                    struct ArrowArray *array) {
    Arena *arena = decoder->active;
    if (!arena) return 0;
    for (size_t i = 0; i < arena->count; ++i) {
        Field *field = &arena->fields[i];
        bool view = field->kind >= UTF8;
        bool payload = view && field->payload.len;
        field->schema.release = schema_release;
        field->buffers[0] = field->nulls ? field->validity.data : NULL;
        field->buffers[1] = field->values.data;
        field->buffers[2] = payload ? field->payload.data : NULL;
        field->buffers[3] = &field->payload_size;
        field->payload_size = (int64_t)field->payload.len;
        field->array = (struct ArrowArray){
            .length = (int64_t)arena->rows, .null_count = field->nulls,
            .n_buffers = view ? (payload ? 4 : 3) : 2, .buffers = field->buffers,
            .release = child_release,
        };
    }
    *schema = (struct ArrowSchema){.format = "+s", .n_children = (int64_t)arena->count,
        .children = arena->schemas, .release = schema_release};
    *array = (struct ArrowArray){.length = (int64_t)arena->rows, .n_buffers = 1,
        .buffers = &arena->root_buffer, .n_children = (int64_t)arena->count,
        .children = arena->arrays, .release = arena_release, .private_data = arena};
    atomic_fetch_add_explicit(&arena->refs, 1, memory_order_relaxed);
    decoder->active = NULL;
    return 1;
}

void keel_pg_copy_range(uint8_t *out, int64_t dest, const uint8_t *in, int64_t start, int64_t len) {
    memcpy(out + dest, in + start, (size_t)len);
}

static void put16(uint8_t *out, uint16_t value) {
    out[0] = (uint8_t)(value >> 8);
    out[1] = (uint8_t)value;
}

static void put32(uint8_t *out, uint32_t value) {
    put16(out, (uint16_t)(value >> 16));
    put16(out + 2, (uint16_t)value);
}

static void put64(uint8_t *out, uint64_t value) {
    put32(out, (uint32_t)(value >> 32));
    put32(out + 4, (uint32_t)value);
}

static int encode_numeric(uint8_t *out, Decimal128 value, int32_t scale, UInt128 limit) {
    UInt128 raw = (UInt128)(uint64_t)value.hi << 64 | value.lo;
    UInt128 magnitude = value.hi < 0 ? -raw : raw;
    if (magnitude > limit || scale > 16383) return COPY_INVALID;

    // Express the decimal scale as a group shift plus a factor below 10000.
    // Multiply each group separately so a 38-digit coefficient fits.
    int64_t power = -(int64_t)scale;
    unsigned remainder = (unsigned)((power % 4 + 4) % 4);
    int64_t weight = (power - remainder) / 4;
    unsigned multiplier = remainder == 3 ? 1000 : remainder == 2 ? 100 : remainder == 1 ? 10 : 1;
    uint16_t digits[11];
    unsigned count = 0, start = 0, carry = 0;
    while (magnitude || carry) {
        unsigned product = (unsigned)(magnitude % 10000) * multiplier + carry;
        digits[count++] = (uint16_t)(product % 10000);
        carry = product / 10000;
        magnitude /= 10000;
    }
    if (count) {
        weight += count - 1;
        if (weight < INT16_MIN || weight > INT16_MAX) return COPY_INVALID;
        while (!digits[start]) ++start;
    } else {
        weight = 0;
    }
    put16(out, (uint16_t)(count - start));
    put16(out + 2, (uint16_t)weight);
    put16(out + 4, value.hi < 0 ? 0x4000 : 0);
    put16(out + 6, scale > 0 ? (uint16_t)scale : 0);
    for (unsigned i = count; i > start; --i) {
        put16(out + 8 + 2 * (count - i), digits[i - 1]);
    }
    return (int)(8 + 2 * (count - start));
}

typedef struct {
    const struct ArrowArray *array;
    enum Kind kind;
    int32_t scale;
    UInt128 limit;
} InputField;

typedef struct {
    int64_t rows, row;
    size_t count, column, pending, payload_len;
    const uint8_t *payload;
    enum Phase phase;
    uint8_t bytes[40];
    InputField fields[];
} Encoder;

Encoder *keel_pg_copy_encoder_new(const struct ArrowSchema *schema, const struct ArrowArray *array) {
    size_t count = (size_t)array->n_children;
    size_t size = sizeof(Encoder) + count * sizeof(InputField);
    Encoder *encoder = resize(NULL, 0, size);
    if (!encoder) return NULL;
    *encoder = (Encoder){.rows = array->length, .count = count};
    for (size_t i = 0; i < count; ++i) {
        InputField *field = &encoder->fields[i];
        const char *format = schema->children[i]->format;
        *field = (InputField){.array = array->children[i]};
        if (format[0] == 'd') {
            // RecordBatch's exporter guarantees this format and precision.
            int precision, scale;
            if (sscanf(format, "d:%d,%d", &precision, &scale) != 2) {
                release(encoder, size);
                return NULL;
            }
            field->kind = DECIMAL128;
            field->limit = coefficient_limit(precision);
            field->scale = scale;
        } else {
            for (size_t kind = 0; kind <= BINARY; ++kind) {
                if (formats[kind] && !strcmp(format, formats[kind])) {
                    field->kind = (enum Kind)kind;
                    break;
                }
            }
        }
    }
    return encoder;
}

void keel_pg_copy_encoder_destroy(Encoder *encoder) {
    release(encoder, sizeof(*encoder) + encoder->count * sizeof(InputField));
}

static int encode_field(Encoder *encoder) {
    const InputField *field = &encoder->fields[encoder->column];
    const struct ArrowArray *array = field->array;
    size_t row = (size_t)(encoder->row + array->offset);
    const uint8_t *valid = array->buffers[0];
    uint8_t mask = (uint8_t)(1u << (row % 8));
    uint8_t *out = encoder->bytes;
    if (valid && !(valid[row / 8] & mask)) {
        put32(out, UINT32_MAX);
        return 4;
    }
    const uint8_t *values = array->buffers[1];
    const uint8_t *slot = values + row * widths[field->kind];
    int len;
    switch (field->kind) {
    case BOOL:
        out[4] = (values[row / 8] & mask) != 0;
        len = 1;
        break;
    case INT64:
    case FLOAT64: {
        uint64_t bits;
        memcpy(&bits, slot, sizeof(bits));
        put64(out + 4, bits);
        len = 8;
        break;
    }
    case DECIMAL128: {
        Decimal128 value;
        memcpy(&value, slot, sizeof(value));
        len = encode_numeric(out + 4, value, field->scale, field->limit);
        if (len < 0) return len;
        break;
    }
    case TIMESTAMP_NS: {
        int64_t ns;
        memcpy(&ns, slot, sizeof(ns));
        if (ns % 1000) return COPY_INVALID;
        put64(out + 4, (uint64_t)(ns / 1000 - pg_epoch_us));
        len = 8;
        break;
    }
    case UTF8:
    case BINARY: {
        View view;
        memcpy(&view, slot, sizeof(view));
        if (view.len > MAX_FIELD) return COPY_LIMIT;
        const uint8_t *bytes = slot + offsetof(View, data.bytes);
        if (view.len > sizeof(view.data.bytes)) {
            const uint8_t *buffer = array->buffers[2 + view.data.ref.index];
            bytes = buffer + view.data.ref.offset;
        }
        if (field->kind == UTF8 && memchr(bytes, 0, view.len)) return COPY_INVALID;
        put32(out, view.len);
        encoder->payload = bytes;
        encoder->payload_len = view.len;
        return 4;
    }
    default:
        return COPY_INVALID;
    }
    put32(out, (uint32_t)len);
    return len + 4;
}

// Stage only one field header/scalar at a time. Larger fields can span
// CopyData messages and borrow the Arrow payload until they have been sent.
int64_t keel_pg_copy_encoder_fill(Encoder *encoder, uint8_t *out, int64_t capacity) {
    out += 5; // Leave room for the CopyData tag and length.
    size_t used = 0;
    while (used < (size_t)capacity) {
        if (encoder->pending || encoder->payload_len) {
            const uint8_t *data = encoder->pending ? encoder->bytes : encoder->payload;
            size_t len = encoder->pending ? encoder->pending : encoder->payload_len;
            size_t room = (size_t)capacity - used;
            size_t take = len < room ? len : room;
            memcpy(out + used, data, take);
            used += take;
            if (encoder->pending) {
                encoder->pending -= take;
                if (encoder->pending) memmove(encoder->bytes, data + take, encoder->pending);
            } else {
                encoder->payload += take;
                encoder->payload_len -= take;
            }
            continue;
        }
        switch (encoder->phase) {
        case HEADER:
            memcpy(encoder->bytes, signature, sizeof(signature));
            memset(encoder->bytes + sizeof(signature), 0, 8);
            encoder->pending = 19;
            encoder->phase = TUPLE;
            break;
        case TUPLE:
            encoder->pending = 2;
            if (encoder->row == encoder->rows) {
                put16(encoder->bytes, UINT16_MAX);
                encoder->phase = TRAILER;
            } else {
                put16(encoder->bytes, (uint16_t)encoder->count);
                if (encoder->count) encoder->phase = FIELD;
                else ++encoder->row;
            }
            break;
        case FIELD: {
            int size = encode_field(encoder);
            if (size < 0) return size;
            encoder->pending = (size_t)size;
            if (++encoder->column == encoder->count) {
                encoder->column = 0;
                ++encoder->row;
                encoder->phase = TUPLE;
            }
            break;
        }
        case TRAILER:
            return (int64_t)used;
        default:
            return COPY_INVALID;
        }
    }
    return (int64_t)used;
}
