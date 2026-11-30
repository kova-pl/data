/* Independent C Data producer and consumer. Compile with ARROW_INTEROP_STANDALONE
 * to exercise the native API directly as well as through the Keel test. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct ArrowSchema {
    const char *format, *name, *metadata;
    int64_t flags, n_children;
    struct ArrowSchema **children;
    struct ArrowSchema *dictionary;
    void (*release)(struct ArrowSchema *);
    void *private_data;
};

struct ArrowArray {
    int64_t length, null_count, offset, n_buffers, n_children;
    const void **buffers;
    struct ArrowArray **children;
    struct ArrowArray *dictionary;
    void (*release)(struct ArrowArray *);
    void *private_data;
};

typedef struct {
    int32_t size;
    uint8_t payload[12];
} ForeignView;

_Static_assert(sizeof(ForeignView) == 16, "view slot ABI");

enum { BOOL, INT, FLOAT, DECIMAL, STAMP, TEXT, BINARY, N_FIELDS };
enum { TEXT_CAPACITY = 1 + 2 * TEXT, N_CAPACITIES = TEXT_CAPACITY + 5 + 3 };

typedef struct {
    struct ArrowSchema schema, fields[N_FIELDS], *field_ptrs[N_FIELDS];
    struct ArrowArray array, columns[N_FIELDS], *column_ptrs[N_FIELDS];
    const void *root_buffers[1], *buffers[N_FIELDS][5];
    int64_t capacities[N_CAPACITIES], payload_sizes[2];
    uint8_t root_bitmap, text_bitmap, bools;
    int64_t integers[6];
    double floats[6];
    uint8_t decimals[6][16];
    ForeignView text[6], binary[6];
    char name[5], text_format[3], payload[16];
    int schemas_released, arrays_released;
} Foreign;

static void foreign_field_release(struct ArrowSchema *schema) {
    Foreign *f = schema->private_data;
    schema->release = NULL;
    ++f->schemas_released;
}

static void foreign_column_release(struct ArrowArray *array) {
    Foreign *f = array->private_data;
    array->release = NULL;
    ++f->arrays_released;
}

static void foreign_schema_release(struct ArrowSchema *schema) {
    schema->release = NULL;
    for (int64_t i = 0; i < schema->n_children; ++i)
        schema->children[i]->release(schema->children[i]);
}

static void foreign_array_release(struct ArrowArray *array) {
    array->release = NULL;
    for (int64_t i = 0; i < array->n_children; ++i)
        array->children[i]->release(array->children[i]);
}

static void make_foreign(Foreign *f) {
    *f = (Foreign){0};
    f->root_bitmap = 0xfc;
    f->text_bitmap = 0xee;
    f->bools = 0x28;
    f->integers[3] = 30;
    f->integers[4] = -40;
    f->integers[5] = 50;
    f->floats[4] = 0.25;
    memset(f->decimals[3], 0xff, 16);
    memcpy(f->name, "text", 5);
    memcpy(f->text_format, "vu", 3);
    memcpy(f->payload, "!!abcdefghijklm", 16);
    f->payload_sizes[1] = 15;
    f->text[3].size = 12;
    memcpy(f->text[3].payload, "\xc3\xa9" "1234567890", 12);
    memset(&f->text[0], 0xff, sizeof(ForeignView)); /* Before child offset. */
    memset(&f->text[4], 0xff, sizeof(ForeignView)); /* Null slot. */
    f->text[5] = (ForeignView){13, {'a', 'b', 'c', 'd', 1, 0, 0, 0, 2, 0, 0, 0}};
    f->binary[5] = (ForeignView){2, {0xff, 0}};

    const char *formats[] = {"b", "l", "g", "d:38,-2,128", "tsn:", f->text_format, "vz"};
    const void *values[] = {&f->bools, f->integers, f->floats, f->decimals,
                            f->integers, f->text, f->binary};
    const int64_t value_sizes[] = {1, sizeof(f->integers), sizeof(f->floats), sizeof(f->decimals),
                                   sizeof(f->integers), sizeof(f->text), sizeof(f->binary)};
    f->root_buffers[0] = &f->root_bitmap;
    f->schema = (struct ArrowSchema){.format = "+s", .n_children = N_FIELDS,
        .children = f->field_ptrs, .release = foreign_schema_release, .private_data = f};
    f->array = (struct ArrowArray){.length = 3, .offset = 2, .null_count = -1, .n_buffers = 1,
        .n_children = N_FIELDS, .buffers = f->root_buffers, .children = f->column_ptrs,
        .release = foreign_array_release, .private_data = f};

    int cap = 0;
    f->capacities[cap++] = 1;
    for (int i = 0; i < N_FIELDS; ++i) {
        f->field_ptrs[i] = &f->fields[i];
        f->column_ptrs[i] = &f->columns[i];
        f->fields[i] = (struct ArrowSchema){.format = formats[i], .release = foreign_field_release,
                                           .private_data = f};
        f->columns[i] = (struct ArrowArray){.length = 5, .offset = 1, .n_buffers = 2,
            .buffers = f->buffers[i], .release = foreign_column_release, .private_data = f};
        f->buffers[i][1] = values[i];
        f->capacities[cap++] = i == TEXT ? 1 : 0;
        f->capacities[cap++] = value_sizes[i];
        if (i == TEXT) {
            f->fields[i].flags = 2;
            f->fields[i].name = f->name;
            f->columns[i].null_count = -1;
            f->columns[i].n_buffers = 5;
            f->buffers[i][0] = &f->text_bitmap;
            f->buffers[i][3] = f->payload;
            f->buffers[i][4] = f->payload_sizes;
            f->capacities[cap++] = 0;
            f->capacities[cap++] = sizeof(f->payload);
            f->capacities[cap++] = sizeof(f->payload_sizes);
        } else if (i == BINARY) {
            f->columns[i].n_buffers = 3;
            f->capacities[cap++] = 0;
        }
    }
    assert(cap == N_CAPACITIES);
}

Foreign *arrow_foreign_create(void) {
    Foreign *f = malloc(sizeof(*f));
    assert(f);
    make_foreign(f);
    return f;
}

struct ArrowSchema *arrow_foreign_schema(Foreign *f) { return &f->schema; }
struct ArrowArray *arrow_foreign_array(Foreign *f) { return &f->array; }
int64_t *arrow_foreign_capacities(Foreign *f) { return f->capacities; }
int64_t arrow_foreign_capacity_count(void) { return N_CAPACITIES; }
int64_t arrow_foreign_num_children(void) { return N_FIELDS; }

bool arrow_foreign_is_borrowed(Foreign *f, struct ArrowSchema *schema, struct ArrowArray *array) {
    return schema == &f->schema && array == &f->array &&
        schema->release == foreign_schema_release && array->release == foreign_array_release;
}

void arrow_foreign_destroy(Foreign *f) {
    assert(!f->schema.release && !f->array.release);
    assert(f->schemas_released == N_FIELDS && f->arrays_released == N_FIELDS);
    free(f);
}

typedef struct {
    struct ArrowSchema schema;
    struct ArrowArray array;
} Pair;

Pair *arrow_foreign_outputs(void) {
    Pair *pair = calloc(1, sizeof(*pair));
    assert(pair);
    return pair;
}

struct ArrowSchema *arrow_foreign_out_schema(Pair *p) { return &p->schema; }
struct ArrowArray *arrow_foreign_out_array(Pair *p) { return &p->array; }

void arrow_foreign_destroy_outputs(Pair *p) {
    assert(!p->schema.release && !p->array.release);
    free(p);
}

static void assert_schema(const struct ArrowSchema *schema) {
    assert(schema->release && !strcmp(schema->format, "+s") && schema->n_children == N_FIELDS);
    assert(!strcmp(schema->children[DECIMAL]->format, "d:38,-2,128"));
    const struct ArrowSchema *text = schema->children[TEXT];
    assert(text->release && text->flags == 2 && !strcmp(text->format, "vu"));
    assert(!strcmp(text->name, "text"));
}

static void assert_array(const struct ArrowArray *array) {
    assert(array->release && array->offset == 0 && array->length == 3 && array->null_count == 0);
    assert(array->n_buffers == 1 && !array->buffers[0] && array->n_children == N_FIELDS);
    for (int i = 0; i < N_FIELDS; ++i)
        assert(array->children[i]->offset == 0 && array->children[i]->length == 3);

    assert(*(const uint8_t *)array->children[BOOL]->buffers[1] == 5);
    assert(((const int64_t *)array->children[INT]->buffers[1])[1] == -40);
    assert(((const double *)array->children[FLOAT]->buffers[1])[1] == 0.25);
    assert(((const uint8_t *)array->children[DECIMAL]->buffers[1])[15] == 0xff);
    assert(((const int64_t *)array->children[STAMP]->buffers[1])[2] == 50);

    const struct ArrowArray *text = array->children[TEXT];
    assert(text->null_count == 1 && text->n_buffers == 5 && !text->buffers[2]);
    assert(*(const uint8_t *)text->buffers[0] == 5);
    const ForeignView *views = text->buffers[1];
    const int64_t *sizes = text->buffers[4];
    assert(views[0].size == 12 && views[0].payload[0] == 0xc3 && views[0].payload[11] == '0');
    assert(views[1].size == 0);
    assert(views[2].size == 13 && views[2].payload[4] == 1 && views[2].payload[8] == 2);
    assert(sizes[0] == 0 && sizes[1] == 15 && !memcmp((const char *)text->buffers[3] + 2, "abcdefghijklm", 13));

    const struct ArrowArray *binary = array->children[BINARY];
    const ForeignView *bytes = binary->buffers[1];
    assert(binary->n_buffers == 3 && !binary->buffers[2] && binary->null_count == 0);
    assert(bytes[0].size == 0 && bytes[2].size == 2 && bytes[2].payload[0] == 0xff);
}

void arrow_foreign_check_array_release_schema(Pair *p) {
    assert_schema(&p->schema);
    p->schema.release(&p->schema);
    assert(!p->schema.release);
    assert_array(&p->array);
}

void arrow_foreign_check_schema_release_array(Pair *p) {
    assert_array(&p->array);
    p->array.release(&p->array);
    assert(!p->array.release);
    assert_schema(&p->schema);
}

#ifdef ARROW_INTEROP_STANDALONE
#include <stdio.h>

extern int32_t keel_arrow_validate_checked(const struct ArrowSchema *, const struct ArrowArray *,
                                          const int64_t *, int64_t, int64_t, int64_t);
extern int32_t keel_arrow_export(const struct ArrowSchema *, const struct ArrowArray *,
                                 struct ArrowSchema *, struct ArrowArray *);
extern int64_t keel_rt_audit_live_bytes(void);
extern void keel_rt_audit_oom_arm(int64_t);
extern void keel_rt_audit_oom_disarm(void);

static int32_t validate(const Foreign *f, int64_t capacities, int64_t schema_children, int64_t array_children) {
    return keel_arrow_validate_checked(&f->schema, &f->array, f->capacities,
                                       capacities, schema_children, array_children);
}

static void check_malformed(void) {
    Foreign f;
#define REJECT(change) do { \
    make_foreign(&f); \
    change; \
    assert(validate(&f, N_CAPACITIES, N_FIELDS, N_FIELDS) != 0); \
    assert(f.schema.release && f.array.release && !f.schemas_released && !f.arrays_released); \
} while (0)
    REJECT(f.array.offset = INT64_MAX);
    REJECT(f.array.n_buffers = 0);
    REJECT(f.columns[TEXT].length = 4);
    REJECT(f.columns[TEXT].null_count = 0);
    REJECT(f.columns[TEXT].null_count = -2);
    REJECT(f.fields[TEXT].flags = 0);
    REJECT(f.root_bitmap &= ~0x04);
    REJECT(f.capacities[0] = 0);
    REJECT(f.capacities[TEXT_CAPACITY] = 0);
    REJECT(f.capacities[TEXT_CAPACITY + 1]--);
    REJECT(f.capacities[TEXT_CAPACITY + 3] = 14);
    REJECT(f.capacities[TEXT_CAPACITY + 4] = 8);
    REJECT(f.payload_sizes[1] = -1);
    REJECT(f.text[3].size = 1);
    REJECT(f.text[3].payload[0] = 0xff);
    REJECT(f.text[5].size = -1);
    REJECT(f.text[5].size = 14);
    REJECT(f.text[5].payload[0] = '!');
    REJECT(f.text[5].payload[4] = 2);
    REJECT(f.text[5].payload[7] = 0x80);
    REJECT(f.text[5].payload[11] = 0x80);
    REJECT(f.text[5].payload[8] = 3);
    REJECT(f.fields[TEXT].name = "\xff");
    REJECT(f.fields[TEXT].metadata = "");
    REJECT(f.fields[TEXT].dictionary = &f.fields[TEXT]);
    REJECT(f.fields[DECIMAL].format = "d:39,0");
    REJECT(f.fields[DECIMAL].format = "d:38,-2147483649");
    REJECT(f.fields[DECIMAL].format = "d:38,0,256");
#undef REJECT
    make_foreign(&f);
    f.root_buffers[0] = NULL;
    f.capacities[0] = 0;
    assert(validate(&f, N_CAPACITIES, N_FIELDS, N_FIELDS) == 2);
    make_foreign(&f);
    f.columns[INT].null_count = -1;
    assert(validate(&f, N_CAPACITIES, N_FIELDS, N_FIELDS) == 2);

    make_foreign(&f);
    assert(validate(&f, N_CAPACITIES, N_FIELDS - 1, N_FIELDS) != 0);
    assert(validate(&f, N_CAPACITIES, N_FIELDS, N_FIELDS - 1) != 0);
    assert(validate(&f, N_CAPACITIES - 1, N_FIELDS, N_FIELDS) != 0);
    assert(validate(&f, N_CAPACITIES, N_FIELDS, N_FIELDS) == 0);
    f.columns[TEXT].length = 4;
    Pair pair = {0};
    assert(keel_arrow_export(&f.schema, &f.array, &pair.schema, &pair.array) != 0);
    assert(!pair.schema.release && !pair.array.release && !pair.schema.format && !pair.array.buffers);
}

static void check_empty(void) {
    Foreign f;
    make_foreign(&f);
    f.array.length = 0;
    f.array.offset = 5;
    f.root_buffers[0] = NULL;
    f.capacities[0] = 0;
    assert(validate(&f, N_CAPACITIES, N_FIELDS, N_FIELDS) == 0);
    Pair p = {0};
    assert(keel_arrow_export(&f.schema, &f.array, &p.schema, &p.array) == 0);
    assert(!p.array.offset && !p.array.length);
    for (int i = 0; i < N_FIELDS; ++i) {
        const struct ArrowArray *column = p.array.children[i];
        assert(!column->offset && !column->length && !column->null_count);
        assert(!column->buffers[0] && !column->buffers[1]);
    }
    p.array.release(&p.array);
    p.schema.release(&p.schema);
}

static void check_allocations(void) {
    int64_t before = keel_rt_audit_live_bytes();
    for (int64_t budget = 0; budget < 128; ++budget) {
        Foreign *f = arrow_foreign_create();
        Pair p = {0};
        keel_rt_audit_oom_arm(budget);
        int32_t status = keel_arrow_export(&f->schema, &f->array, &p.schema, &p.array);
        keel_rt_audit_oom_disarm();
        f->array.release(&f->array);
        f->schema.release(&f->schema);
        arrow_foreign_destroy(f);
        if (!status) {
            arrow_foreign_check_array_release_schema(&p);
            p.array.release(&p.array);
            assert(keel_rt_audit_live_bytes() == before);
            printf("Arrow C Data allocation sweep passed (%lld failure points)\n", (long long)budget);
            return;
        }
        assert(status == 1);
        assert(!p.schema.release && !p.array.release && !p.schema.format && !p.array.buffers);
        assert(keel_rt_audit_live_bytes() == before);
    }
    assert(false);
}

int main(void) {
    check_malformed();
    check_empty();
    check_allocations();
    return 0;
}
#endif
