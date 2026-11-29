#include "arrow.h"
#include "columnar.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

void keel_col_destroy(int64_t handle);
int64_t keel_col_slice(int64_t handle, int64_t start, int64_t length);
int64_t keel_col_select(int64_t handle, int64_t length);
void keel_col_select_row(int64_t source, int64_t row, int64_t target, int64_t index);
void keel_col_finish_selection(int64_t handle);

static size_t live_bytes;
static int64_t allocations_left = -1;

bool keel_rt_audit_allow_alloc(void) {
    if (allocations_left < 0) return true;
    if (!allocations_left) return false;
    --allocations_left;
    return true;
}

void keel_rt_audit_resize(size_t old_size, size_t new_size) {
    assert(live_bytes >= old_size);
    live_bytes = live_bytes - old_size + new_size;
}

typedef struct {
    int schema, field, array, column;
} Releases;

static void release_field(struct ArrowSchema *schema) {
    Releases *counts = schema->private_data;
    assert(++counts->field == 1);
    schema->release = NULL;
}

static void release_schema(struct ArrowSchema *schema) {
    Releases *counts = schema->private_data;
    assert(++counts->schema == 1);
    schema->release = NULL;
    schema->children[0]->release(schema->children[0]);
}

static void release_column(struct ArrowArray *array) {
    Releases *counts = array->private_data;
    assert(++counts->column == 1);
    array->release = NULL;
}

static void release_array(struct ArrowArray *array) {
    Releases *counts = array->private_data;
    assert(++counts->array == 1);
    array->release = NULL;
    array->children[0]->release(array->children[0]);
}

typedef struct {
    struct ArrowSchema schema, field, *fields[1];
    struct ArrowArray array, column, *children[1];
    const void *root_buffers[1], *column_buffers[4];
    int64_t capacities[6], payload_size;
    View views[3];
    uint8_t validity;
    Releases releases;
} Foreign;

static const char payload[] = "!!abcdefghijklm";

static void setup(Foreign *f) {
    *f = (Foreign){0};
    f->fields[0] = &f->field;
    f->children[0] = &f->column;
    f->schema = (struct ArrowSchema){.format = "+s", .n_children = 1, .children = f->fields,
        .release = release_schema, .private_data = &f->releases};
    f->field = (struct ArrowSchema){.format = "vu", .name = "foreign text field",
        .flags = ARROW_FLAG_NULLABLE, .release = release_field, .private_data = &f->releases};
    f->array = (struct ArrowArray){.length = 3, .n_buffers = 1, .n_children = 1,
        .buffers = f->root_buffers, .children = f->children, .release = release_array,
        .private_data = &f->releases};
    f->column = (struct ArrowArray){.length = 3, .null_count = -1, .n_buffers = 4,
        .buffers = f->column_buffers, .release = release_column, .private_data = &f->releases};
    f->validity = 3;
    f->views[0].len = 12;
    memcpy(f->views[0].data.bytes, "abcdefghijkl", 12);
    f->views[1] = (View){.len = 13, .data.ref.offset = 2};
    memcpy(f->views[1].data.ref.prefix, "abcd", 4);
    memset(&f->views[2], 0xff, sizeof(View)); // Null slots may contain arbitrary data.
    f->payload_size = sizeof(payload) - 1;
    f->column_buffers[0] = &f->validity;
    f->column_buffers[1] = f->views;
    f->column_buffers[2] = payload;
    f->column_buffers[3] = &f->payload_size;
    f->capacities[1] = 1;
    f->capacities[2] = sizeof(f->views);
    f->capacities[3] = f->payload_size;
    f->capacities[4] = sizeof(f->payload_size);
}

static void assert_pending(const Foreign *f) {
    assert(f->schema.release == release_schema && f->array.release == release_array);
    assert(f->releases.schema == 0 && f->releases.field == 0);
    assert(f->releases.array == 0 && f->releases.column == 0);
}

static void assert_released(const Foreign *f) {
    assert(f->releases.schema == 1 && f->releases.field == 1);
    assert(f->releases.array == 1 && f->releases.column == 1);
    assert(live_bytes == 0);
}

static void check_negative(void) {
    Foreign f;
    unsigned cases = 0;

#define REJECT(change, count, error) do { \
    setup(&f); \
    change; \
    assert(keel_col_import_checked(&f.schema, &f.array, f.capacities, count, 1, 1) == (error)); \
    assert_pending(&f); \
    f.schema.release(&f.schema); \
    f.array.release(&f.array); \
    assert_released(&f); \
    ++cases; \
} while (0)

    REJECT(f.array.length = -1, 5, COL_ARROW);
    REJECT(f.array.offset = -1, 5, COL_ARROW);
    REJECT(f.array.length = INT64_MAX; f.array.offset = 1, 5, COL_ARROW);
    REJECT(f.column.length = 2, 5, COL_ARROW);
    REJECT(f.column.length = INT64_MAX; f.column.offset = 1, 5, COL_ARROW);
    REJECT(f.column.null_count = -2, 5, COL_ARROW);
    REJECT(f.column.null_count = 4, 5, COL_ARROW);
    REJECT(f.column.null_count = 0, 5, COL_BITMAP);
    REJECT(f.field.flags = 0, 5, COL_BITMAP);
    REJECT(f.column.null_count = 1; f.column_buffers[0] = NULL, 5, COL_BITMAP);
    REJECT(f.capacities[1] = 0, 5, COL_BITMAP);
    REJECT(f.capacities[1] = -1, 5, COL_BITMAP);
    REJECT(f.root_buffers[0] = &f.validity; f.capacities[0] = 1, 5, COL_BITMAP);
    REJECT(f.array.n_children = 2, 5, COL_ARROW);
    REJECT(f.column.n_buffers = 2, 5, COL_ARROW);
    REJECT(f.column.n_buffers = INT64_MAX, 5, COL_ARROW);
    REJECT(f.column.buffers = NULL, 5, COL_ARROW);
    REJECT(f.column.dictionary = &f.column, 5, COL_ARROW);
    REJECT(f.field.format = "u", 5, COL_TYPE);
    REJECT(f.field.format = "d:2147483648,0", 5, COL_TYPE);
    REJECT(f.field.format = "d:38,-2147483649", 5, COL_TYPE);
    REJECT(f.field.format = "d:38,2,256", 5, COL_TYPE);
    REJECT(f.field.name = "\xff", 5, COL_SCHEMA);
    REJECT(f.capacities[2]--, 5, COL_ARROW);
    REJECT(f.column_buffers[1] = (const uint8_t *)f.views + 1, 5, COL_ARROW);
    REJECT(f.field.format = "l"; f.column.n_buffers = 2;
           f.column_buffers[1] = (const uint8_t *)f.views + 1, 3, COL_ARROW);
    REJECT(f.field.format = "l"; f.column.n_buffers = 2; f.capacities[2] = 23, 3, COL_ARROW);
    REJECT(f.views[1].len = UINT32_MAX, 5, COL_VIEW);
    REJECT(f.views[1].len = 14, 5, COL_VIEW);
    REJECT(f.views[1].data.ref.index = 1, 5, COL_VIEW);
    REJECT(f.views[1].data.ref.index = UINT32_MAX, 5, COL_VIEW);
    REJECT(f.views[1].data.ref.offset = INT32_MAX, 5, COL_VIEW);
    REJECT(f.views[1].data.ref.offset = UINT32_MAX, 5, COL_VIEW);
    REJECT(f.views[1].data.ref.prefix[3] = '!', 5, COL_VIEW);
    REJECT(f.views[0].len = 1, 5, COL_VIEW); // Nonzero inline padding.
    REJECT(f.views[0].data.bytes[0] = 0xff, 5, COL_VIEW);
    REJECT(f.payload_size = -1, 5, COL_VIEW);
    REJECT(f.column_buffers[2] = NULL, 5, COL_VIEW);
    REJECT(f.column_buffers[3] = NULL, 5, COL_VIEW);
    REJECT(f.capacities[3]--, 5, COL_VIEW);
    REJECT(f.capacities[4]--, 5, COL_VIEW);
    REJECT(f.column_buffers[3] = (const uint8_t *)&f.payload_size + 1, 5, COL_VIEW);
    REJECT((void)0, 4, COL_ARROW);
    REJECT((void)0, 6, COL_ARROW);
#undef REJECT

    setup(&f);
    assert(keel_col_import_checked(&f.schema, &f.array, NULL, 5, 1, 1) == COL_ARROW);
    assert_pending(&f);
    f.schema.release(&f.schema);
    f.array.release(&f.array);
    assert_released(&f);
    printf("columnar C malformed imports PASS (%u cases)\n", cases + 1);
}

static void check_truncated_bitmap(void) {
    Foreign f;
    setup(&f);
    const uint8_t bitmap[] = {0xff};
    const int64_t values[9] = {0};
    const int64_t capacities[] = {0, sizeof(bitmap), sizeof(values)};
    f.array.length = 9;
    f.field.format = "l";
    f.column.length = 9;
    f.column.n_buffers = 2;
    f.column.null_count = 1;
    f.column_buffers[0] = bitmap;
    f.column_buffers[1] = values;

    assert(keel_col_import(&f.schema, &f.array, capacities, 3, 1, 1) == COL_BITMAP);
    assert_pending(&f);
    f.schema.release(&f.schema);
    f.array.release(&f.array);
    assert_released(&f);
    puts("columnar C truncated validity bitmap PASS");
}

static void check_child_bounds(void) {
    Foreign f;
    setup(&f);
    struct ArrowSchema second_field = f.field;
    second_field.format = "?";
    struct ArrowSchema *fields[] = {&f.field, &second_field};
    struct ArrowArray *columns[] = {&f.column, &f.column};
    const int64_t capacities[] = {0, 1, sizeof(f.views), sizeof(payload) - 1, sizeof(int64_t),
                                     1, sizeof(f.views), sizeof(payload) - 1, sizeof(int64_t)};
    f.schema.n_children = f.array.n_children = 2;

    // Both tables and the capacities describe just the first child.
    assert(keel_col_import_checked(&f.schema, &f.array, capacities, 5, 1, 1) == COL_ARROW);
    // Enough capacities for both children, but only one table has two slots.
    f.schema.children = fields;
    assert(keel_col_import_checked(&f.schema, &f.array, capacities, 9, 2, 1) == COL_ARROW);
    f.schema.children = f.fields;
    f.array.children = columns;
    assert(keel_col_import_checked(&f.schema, &f.array, capacities, 9, 1, 2) == COL_ARROW);
    // The first view exhausts the capacities. Reject the missing bounds
    // before inspecting the second field (which would return COL_TYPE).
    f.schema.children = fields;
    assert(keel_col_import_checked(&f.schema, &f.array, capacities, 5, 2, 2) == COL_ARROW);

    assert_pending(&f);
    f.schema.release(&f.schema);
    f.array.release(&f.array);
    assert_released(&f);
    puts("columnar C child table and capacity bounds PASS");
}

static void check_moves(void) {
    Foreign f;
    setup(&f);
    f.array.offset = 1;
    f.array.length = 1;
    f.column.offset = 1;
    f.column.length = 2;
    f.validity = 6;
    f.views[2] = f.views[1];

    int64_t batch = keel_col_import_checked(&f.schema, &f.array, f.capacities, 5, 1, 1);
    assert(batch > 0);
    assert(!f.schema.release && !f.array.release);
    assert(f.releases.schema == 1 && f.releases.field == 1 && f.releases.array == 0);
    int64_t sliced = keel_col_slice(batch, 0, 1);
    assert(sliced > 0);
    keel_col_destroy(batch);

    struct ArrowSchema schema = {0};
    struct ArrowArray array = {0};
    assert(!keel_col_export(sliced, &schema, &array));
    assert(!strcmp(schema.format, "+s") && !strcmp(schema.children[0]->format, "vu"));
    assert(array.length == 1 && array.offset == 0 && array.n_buffers == 1);
    struct ArrowArray *column = array.children[0];
    assert(column->offset == 2 && column->null_count == 0 && column->n_buffers == 4);
    assert(column->buffers[1] == f.views && column->buffers[2] == payload);
    assert(column->buffers[3] == &f.payload_size);

    int64_t taken = keel_col_select(sliced, 2);
    assert(taken > 0);
    keel_col_select_row(sliced, 0, taken, 0);
    keel_col_select_row(sliced, 0, taken, 1);
    keel_col_finish_selection(taken);
    const Batch *selection = (const Batch *)(intptr_t)taken;
    assert(selection->storage->columns[0].values == (const uint8_t *)f.views);

    struct ArrowSchema taken_schema = {0};
    struct ArrowArray taken_array = {0};
    assert(!keel_col_export(taken, &taken_schema, &taken_array));
    column = taken_array.children[0];
    assert(column->length == 2 && column->offset == 0);
    assert(column->buffers[1] != f.views && column->buffers[2] == payload);
    assert(!memcmp(column->buffers[1], &f.views[2], sizeof(View)));
    assert(!memcmp((const View *)column->buffers[1] + 1, &f.views[2], sizeof(View)));
    keel_col_destroy(taken);
    taken_array.release(&taken_array);
    taken_schema.release(&taken_schema);

    // The consumer may move the child descriptors before releasing their bases.
    struct ArrowSchema moved_field = *schema.children[0];
    struct ArrowArray moved_column = *array.children[0];
    schema.children[0]->release = NULL;
    array.children[0]->release = NULL;
    schema.release(&schema);
    array.release(&array);
    keel_col_destroy(sliced);
    assert(f.releases.array == 0);
    assert(((const View *)moved_column.buffers[1])[2].len == 13);
    moved_column.release(&moved_column);
    assert(f.releases.array == 1 && f.releases.column == 1);
    assert(!strcmp(moved_field.name, "foreign text field"));
    moved_field.release(&moved_field);
    assert(!moved_field.release && !moved_column.release);
    assert_released(&f);

    // Arrow permits padded bitmaps and the unknown null-count sentinel.
    setup(&f);
    const uint8_t padded_bitmap[] = {3, 0};
    f.column_buffers[0] = padded_bitmap;
    f.capacities[1] = sizeof(padded_bitmap);
    batch = keel_col_import_checked(&f.schema, &f.array, f.capacities, 5, 1, 1);
    assert(batch > 0);
    keel_col_destroy(batch);
    assert_released(&f);
    puts("columnar C offsets, retention, and release PASS");
}

static void check_oom(void) {
    Foreign f;
    int64_t budget, batch;
    for (budget = 0;; ++budget) {
        assert(budget < 16);
        setup(&f);
        allocations_left = budget;
        batch = keel_col_import(&f.schema, &f.array, f.capacities, 5, 1, 1);
        if (batch > 0) break;
        assert(batch == COL_OOM && live_bytes == 0);
        assert_pending(&f);
        f.schema.release(&f.schema);
        f.array.release(&f.array);
        assert_released(&f);
    }
    int64_t import_failures = budget;
    allocations_left = -1;
    int64_t taken = keel_col_select(batch, 2);
    assert(taken > 0);
    keel_col_select_row(batch, 2, taken, 0);
    keel_col_select_row(batch, 1, taken, 1);
    keel_col_finish_selection(taken);

    size_t batch_bytes = live_bytes;
    for (budget = 0;; ++budget) {
        assert(budget < 16);
        struct ArrowSchema schema = {0};
        struct ArrowArray array = {0};
        allocations_left = budget;
        int64_t status = keel_col_export(taken, &schema, &array);
        if (!status) {
            schema.release(&schema);
            array.release(&array);
            break;
        }
        assert(status == COL_OOM && !schema.release && !array.release);
        assert(live_bytes == batch_bytes && f.releases.array == 0);
    }
    allocations_left = -1;
    keel_col_destroy(taken);
    keel_col_destroy(batch);
    assert_released(&f);
    printf("columnar C failure cleanup PASS (%lld import, %lld export allocation failures)\n",
        (long long)import_failures, (long long)budget);
}

int main(void) {
    check_negative();
    check_truncated_bitmap();
    check_child_bounds();
    check_moves();
    check_oom();
    return 0;
}
