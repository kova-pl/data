#include "../../x/pg/native/batch_copy.c"

#include <assert.h>

static size_t live;
static int64_t fail_after = -1;

bool keel_rt_audit_allow_alloc(void) {
    if (fail_after < 0) return true;
    if (fail_after-- == 0) return false;
    return true;
}

void keel_rt_audit_resize(size_t old_size, size_t new_size) {
    assert(old_size <= live);
    live = live - old_size + new_size;
}

extern void keel_col_destroy(int64_t batch);
extern int64_t keel_col_rows(int64_t batch);
extern int64_t keel_col_slice(int64_t batch, int64_t start, int64_t length);

static const uint8_t good[] = {
    'P','G','C','O','P','Y','\n',255,'\r','\n',0,
    0,0,0,1,   // An ignorable flag.
    0,0,0,3,   // Extension length.
    9,8,7,
    0,1, 0,0,0,1, 1,
    0,1, 255,255,255,255,
    0,1, 0,0,0,1, 0,
    0,1, 0,0,0,1, 1,
    0,1, 0,0,0,1, 0,
    255,255
};

static Decoder* decoder_for(int kind, bool nullable, int precision, int scale, int capacity) {
    Decoder* decoder = keel_pg_copy_decoder_new(1, capacity);
    if (!decoder) return NULL;
    if (keel_pg_copy_decoder_field(decoder, 0, kind, nullable, precision, scale, "value", 5)) {
        keel_pg_copy_decoder_destroy(decoder);
        return NULL;
    }
    return decoder;
}

static int decode(const uint8_t* bytes, size_t len, size_t fragment, int kind, bool nullable,
                  int64_t* result) {
    Decoder* decoder = decoder_for(kind, nullable, 38, 3, 50);
    if (!decoder) return COPY_OOM;
    int status = 0;
    for (size_t i = 0; i < len;) {
        size_t take = len - i < fragment ? len - i : fragment;
        int64_t used = keel_pg_copy_decoder_feed(decoder, bytes, (int64_t)i, (int64_t)take);
        if (used < 0) { status = (int)used; break; }
        assert(used == (int64_t)take);
        i += take;
    }
    if (!status && !keel_pg_copy_decoder_finished(decoder)) status = COPY_INVALID;
    if (!status) {
        struct ArrowSchema schema = {0};
        struct ArrowArray array = {0};
        if (keel_pg_copy_decoder_publish(decoder, &schema, &array)) {
            *result = keel_col_import_trusted(&schema, &array);
            if (*result < 0) status = *result == -1 ? COPY_OOM : COPY_INVALID;
        }
        if (schema.release) schema.release(&schema);
        if (array.release) array.release(&array);
    }
    keel_pg_copy_decoder_destroy(decoder);
    return status;
}

static void expect(const uint8_t* bytes, size_t len, int kind, bool nullable, int expected) {
    for (size_t split = 1; split <= len + 1; ++split) {
        int64_t batch = 0;
        assert(decode(bytes, len, split, kind, nullable, &batch) == expected);
        if (batch > 0) keel_col_destroy(batch);
        assert(live == 0);
    }
}

static void malformed(void) {
    expect(good, sizeof(good), BOOL, true, 0);
    for (size_t len = 0; len < sizeof(good); ++len)
        expect(good, len, BOOL, true, COPY_INVALID);
    expect(good, sizeof(good), BOOL, false, COPY_INVALID);

    uint8_t bytes[sizeof(good) + 1] = {0};
    memcpy(bytes, good, sizeof(good));
    expect(bytes, sizeof(bytes), BOOL, true, COPY_INVALID);
    const struct {
        size_t offset;
        uint8_t value;
    } mutations[] = {
        {0, 'X'},   // signature
        {12, 1},    // OID flag
        {15, 128},  // negative extension length
        {23, 2},    // tuple width
        {27, 2},    // bool field width
        {28, 2},    // bool value
        {34, 254},  // negative field length other than NULL
    };
    for (size_t i = 0; i < sizeof(mutations) / sizeof(*mutations); ++i) {
        memcpy(bytes, good, sizeof(good));
        bytes[mutations[i].offset] = mutations[i].value;
        expect(bytes, sizeof(good), BOOL, true, COPY_INVALID);
    }
    memcpy(bytes, good, sizeof(good));
    put32(bytes + 24, MAX_FIELD + 1);
    expect(bytes, sizeof(good), BINARY, true, COPY_LIMIT);

    memcpy(bytes, good, sizeof(good));
    bytes[28] = 0;
    expect(bytes, sizeof(good), UTF8, true, COPY_INVALID);
    bytes[28] = 255; // Illegal UTF-8 validated by the Arrow importer.
    expect(bytes, sizeof(good), UTF8, true, COPY_INVALID);
    expect(bytes, sizeof(good), BINARY, true, 0);

    uint8_t timestamp[35] = {0};
    memcpy(timestamp, signature, sizeof(signature));
    put16(timestamp + 19, 1);
    put32(timestamp + 21, 8);
    put64(timestamp + 25, INT64_MAX);
    put16(timestamp + 33, UINT16_MAX);
    expect(timestamp, sizeof(timestamp), TIMESTAMP_NS, true, COPY_INVALID);
    put64(timestamp + 25, INT64_MIN);
    expect(timestamp, sizeof(timestamp), TIMESTAMP_NS, true, COPY_INVALID);
    put64(timestamp + 25, (uint64_t)(-pg_epoch_us - 1));
    expect(timestamp, sizeof(timestamp), TIMESTAMP_NS, true, 0);
}

static void numeric(void) {
    uint8_t bytes[36];
    Decimal128 value;
    const UInt128 limit = coefficient_limit(38);
    const UInt128 values[] = {0, 1, -1, 1230000, limit, -limit};
    const int32_t scales[] = {-131030, -7, -1, 0, 1, 6, 38, 16383};
    for (size_t i = 0; i < sizeof(values) / sizeof(*values); ++i) {
        UInt128 raw = values[i];
        Decimal128 input = {(uint64_t)raw, (int64_t)(raw >> 64)};
        for (size_t j = 0; j < sizeof(scales) / sizeof(*scales); ++j) {
            int length = encode_numeric(bytes, input, scales[j], limit);
            assert(length >= 8);
            assert(decode_numeric(bytes, (size_t)length, scales[j], limit, &value));
            assert(value.lo == input.lo && value.hi == input.hi);
        }
    }
    const Decimal128 small = {123, 0};
    int len = encode_numeric(bytes, small, 3, limit);
    assert(len > 8);
    assert(!decode_numeric(bytes, (size_t)len, 2, limit, &value)); // Rounding required.
    assert(!decode_numeric(bytes, (size_t)len, 3, 99, &value));    // Precision exceeded.
    assert(!decode_numeric(bytes, (size_t)len - 1, 3, limit, &value));
    put16(bytes + 8, 10000);
    assert(!decode_numeric(bytes, (size_t)len, 3, limit, &value));
    put16(bytes + 8, 1230);
    put16(bytes + 4, 0xc000); // PostgreSQL NaN.
    assert(!decode_numeric(bytes, (size_t)len, 3, limit, &value));
    assert(encode_numeric(bytes, small, 16384, limit) == COPY_INVALID);
}

static int64_t publish(Decoder* decoder, bool has_nulls) {
    struct ArrowSchema schema = {0};
    struct ArrowArray array = {0};
    assert(keel_pg_copy_decoder_publish(decoder, &schema, &array));
    assert((array.children[0]->buffers[0] != NULL) == has_nulls);
    int64_t batch = keel_col_import_trusted(&schema, &array);
    assert(batch > 0 && keel_col_rows(batch) == 1);
    return batch;
}

static void arena_lifetimes(void) {
    Decoder* decoder = decoder_for(BOOL, true, 0, 0, 1);
    assert(decoder);
    assert(keel_pg_copy_decoder_feed(decoder, good, 0, sizeof(good)) == 29);
    int64_t first = publish(decoder, false);
    int64_t slice = keel_col_slice(first, 0, 1);
    keel_col_destroy(first);
    assert(keel_pg_copy_decoder_feed(decoder, good, 29, sizeof(good) - 29) == 6);
    int64_t second = publish(decoder, true);
    assert(keel_pg_copy_decoder_feed(decoder, good, 35, sizeof(good) - 35) == COPY_BUSY);
    keel_col_destroy(second);
    assert(keel_pg_copy_decoder_feed(decoder, good, 35, sizeof(good) - 35) == 7);
    int64_t third = publish(decoder, false);
    keel_pg_copy_decoder_destroy(decoder);
    assert(keel_col_rows(slice) == 1 && keel_col_rows(third) == 1);
    keel_col_destroy(slice);
    keel_col_destroy(third);
    assert(live == 0);
}

static void oom_sweep(void) {
    // Include a fragmented view field, allocation of validity, and all Arrow
    // importer allocations in the same sweep.
    uint8_t bytes[181] = {0};
    memcpy(bytes, signature, sizeof(signature));
    put16(bytes + 19, 1);
    put32(bytes + 21, 148);
    memset(bytes + 25, 'z', 148);
    put16(bytes + 173, 1);
    put32(bytes + 175, UINT32_MAX);
    put16(bytes + 179, UINT16_MAX);
    for (int64_t i = 0;; ++i) {
        assert(i < 100);
        fail_after = i;
        int64_t batch = 0;
        int status = decode(bytes, sizeof(bytes), 1, UTF8, true, &batch);
        fail_after = -1;
        if (!status) {
            assert(keel_col_rows(batch) == 2);
            keel_col_destroy(batch);
            assert(live == 0);
            break;
        }
        assert(status == COPY_OOM && live == 0);
    }
}

int main(void) {
    malformed();
    numeric();
    arena_lifetimes();
    oom_sweep();
    puts("PostgreSQL COPY framing, numeric, arena lifetime, and allocation failures PASS");
}
