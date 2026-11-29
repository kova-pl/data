/* Compiled with the SQLite bridge to read a result batch under its handle lock. */
#include "../../columnar/native/arrow.h"

enum BatchKind { BATCH_BOOL, BATCH_I64, BATCH_F64, BATCH_DECIMAL, BATCH_TIMESTAMP, BATCH_TEXT, BATCH_BLOB };

typedef struct {
    uint32_t len;
    union {
        uint8_t bytes[12];
        struct { uint8_t prefix[4]; uint32_t index, offset; } ref;
    } data;
} SqliteBatchView;

_Static_assert(sizeof(SqliteBatchView) == 16, "Arrow view layout");

typedef struct {
    struct ArrowSchema schema;
    struct ArrowArray array;
    const void* buffers[4];
    char decimal_format[32];
    char* name;
    size_t name_size;
    int32_t kind;
    int64_t null_count, payload_len;
    uint8_t* validity;
    uint8_t* values;
    size_t values_size;
    uint8_t* payload;
    size_t payload_cap;
} SqliteBatchColumn;

typedef struct {
    size_t count, capacity, rows, size;
    const void* root_buffer;
    struct ArrowSchema** schemas;
    struct ArrowArray** arrays;
    SqliteBatchColumn columns[];
} SqliteBatch;

void keel_sqlite_batch_destroy(SqliteBatch* batch) {
    for (size_t i = 0; i < batch->count; ++i) {
        SqliteBatchColumn* col = &batch->columns[i];
        sqlite_audit_free(col->name, col->name_size);
        sqlite_audit_free(col->validity, (batch->capacity + 7) / 8);
        sqlite_audit_free(col->values, col->values_size);
        sqlite_audit_free(col->payload, col->payload_cap);
    }
    sqlite_audit_free(batch, batch->size);
}

SqliteBatch* keel_sqlite_batch_create(int64_t count, int64_t capacity) {
    size_t size = sizeof(SqliteBatch) +
        (size_t)count * (sizeof(SqliteBatchColumn) + sizeof(void*) * 2);
    SqliteBatch* batch = sqlite_audit_calloc(size);
    if (!batch) return NULL;
    batch->count = (size_t)count;
    batch->capacity = (size_t)capacity;
    batch->size = size;
    batch->schemas = (struct ArrowSchema**)(batch->columns + count);
    batch->arrays = (struct ArrowArray**)(batch->schemas + count);
    return batch;
}

static void batch_schema_release(struct ArrowSchema* schema) { schema->release = NULL; }
static void batch_child_release(struct ArrowArray* array) { array->release = NULL; }
static void batch_array_release(struct ArrowArray* array) {
    array->release = NULL;
    keel_sqlite_batch_destroy(array->private_data);
}

int32_t keel_sqlite_batch_field(SqliteBatch* batch, int64_t index, int32_t kind,
                               int32_t nullable, const char* name, int64_t len,
                               int32_t precision, int32_t scale) {
    static const char* const formats[] = {"b", "l", "g", NULL, "tsn:", "vu", "vz"};
    if (kind < BATCH_BOOL || kind > BATCH_BLOB || index < 0 ||
        (size_t)index >= batch->count || len < 0 || (len && !name))
        return KEEL_SQLITE_MISMATCH;
    if ((int64_t)(size_t)len != len || (len && memchr(name, 0, (size_t)len)))
        return KEEL_SQLITE_MISMATCH;
    if (kind == BATCH_DECIMAL && (precision < 1 || precision > 38))
        return KEEL_SQLITE_MISMATCH;
    char* owned_name = sqlite_audit_malloc((size_t)len + 1);
    if (!owned_name) return KEEL_SQLITE_NOMEM;
    if (len) memcpy(owned_name, name, (size_t)len);
    owned_name[len] = 0;
    SqliteBatchColumn* col = &batch->columns[index];
    char* previous_name = col->name;
    size_t previous_name_size = col->name_size;
    col->name = owned_name;
    col->name_size = (size_t)len + 1;
    col->kind = kind;
    col->schema = (struct ArrowSchema){.name = owned_name, .format = formats[kind],
        .flags = nullable ? ARROW_FLAG_NULLABLE : 0, .release = batch_schema_release};
    if (kind == BATCH_DECIMAL) {
        snprintf(col->decimal_format, sizeof(col->decimal_format), "d:%d,%d", precision, scale);
        col->schema.format = col->decimal_format;
    }
    batch->schemas[index] = &col->schema;
    batch->arrays[index] = &col->array;
    sqlite_audit_free(previous_name, previous_name_size);
    return KEEL_SQLITE_OK;
}

static size_t batch_width(int kind) {
    return kind == BATCH_BOOL ? 0 : kind == BATCH_DECIMAL || kind >= BATCH_TEXT ? 16 : 8;
}

static int pack_view(SqliteBatchColumn* col, uint8_t* slot, const void* bytes, size_t len) {
    SqliteBatchView view = {.len = (uint32_t)len};
    if (len <= sizeof(view.data.bytes)) {
        if (len) memcpy(view.data.bytes, bytes, len);
    } else {
        if (len > INT32_MAX - (size_t)col->payload_len) return KEEL_SQLITE_RANGE;
        size_t end = (size_t)col->payload_len + len;
        if (end > col->payload_cap) {
            size_t cap = col->payload_cap ? col->payload_cap * 2 : 64;
            if (cap < end) cap = end;
            uint8_t* data = sqlite_audit_realloc(col->payload, col->payload_cap, cap);
            if (!data) return KEEL_SQLITE_NOMEM;
            col->payload = data;
            col->payload_cap = cap;
        }
        memcpy(col->payload + col->payload_len, bytes, len);
        memcpy(view.data.ref.prefix, bytes, sizeof(view.data.ref.prefix));
        view.data.ref.offset = (uint32_t)col->payload_len;
        col->payload_len = (int64_t)end;
    }
    memcpy(slot, &view, sizeof(view));
    return KEEL_SQLITE_OK;
}

static int scan_batch_cell(sqlite_statement_t* cursor, SqliteBatch* batch, int i) {
    sqlite3_stmt* stmt = cursor->native;
    SqliteBatchColumn* col = &batch->columns[i];
    size_t row = batch->rows;
    int type = sqlite.sqlite3_column_type(stmt, i);
    size_t width = batch_width(col->kind);
    if (!col->values) {
        col->values_size = width ? batch->capacity * width : (batch->capacity + 7) / 8;
        col->values = sqlite_audit_calloc(col->values_size);
        if (!col->values) return KEEL_SQLITE_NOMEM;
    }
    uint8_t mask = (uint8_t)(1u << (row % 8));
    if (type == KEEL_SQLITE_NULL) {
        if (!(col->schema.flags & ARROW_FLAG_NULLABLE)) return KEEL_SQLITE_MISMATCH;
        if (!col->validity) {
            size_t size = (batch->capacity + 7) / 8;
            col->validity = sqlite_audit_malloc(size);
            if (!col->validity) return KEEL_SQLITE_NOMEM;
            memset(col->validity, 0xff, size);
        }
        col->validity[row / 8] &= (uint8_t)~mask;
        ++col->null_count;
        return KEEL_SQLITE_OK;
    }
    uint8_t* slot = col->values + width * row;
    switch (col->kind) {
    case BATCH_BOOL:
    case BATCH_I64:
    case BATCH_TIMESTAMP: {
        if (type != KEEL_SQLITE_INTEGER) return KEEL_SQLITE_MISMATCH;
        int64_t value = sqlite.sqlite3_column_int64(stmt, i);
        if (col->kind == BATCH_BOOL) {
            if (value != 0 && value != 1) return KEEL_SQLITE_MISMATCH;
            if (value) col->values[row / 8] |= mask;
        } else {
            memcpy(slot, &value, sizeof(value));
        }
        return KEEL_SQLITE_OK;
    }
    case BATCH_F64: {
        if (type != KEEL_SQLITE_FLOAT) return KEEL_SQLITE_MISMATCH;
        double value = sqlite.sqlite3_column_double(stmt, i);
        memcpy(slot, &value, sizeof(value));
        return KEEL_SQLITE_OK;
    }
    case BATCH_TEXT:
    case BATCH_BLOB:
    case BATCH_DECIMAL: {
        bool text = col->kind == BATCH_TEXT;
        if (type != (text ? KEEL_SQLITE_TEXT : KEEL_SQLITE_BLOB)) return KEEL_SQLITE_MISMATCH;
        const uint8_t* data = text ? sqlite.sqlite3_column_text(stmt, i) : sqlite.sqlite3_column_blob(stmt, i);
        int size = sqlite.sqlite3_column_bytes(stmt, i);
        if (!data && (text || size ||
            primary_code(sqlite.sqlite3_errcode(cursor->db->native)) == KEEL_SQLITE_NOMEM))
            return KEEL_SQLITE_NOMEM;
        if (col->kind != BATCH_DECIMAL) return pack_view(col, slot, data, (size_t)size);
        if (size != 16) return KEEL_SQLITE_MISMATCH;
        uint64_t words[2] = {0};
        for (unsigned j = 0; j < 16; ++j) words[j / 8] |= (uint64_t)data[j] << (8 * (j % 8));
        memcpy(slot, words, sizeof(words));
        return KEEL_SQLITE_OK;
    }
    default:
        return KEEL_SQLITE_MISMATCH;
    }
}

static int start_batch_scan(sqlite_statement_t* stmt, int64_t columns) {
    if (stmt->on_row || stmt->done || columns == 0 ||
        columns != sqlite.sqlite3_column_count(stmt->native))
        return record(stmt->db, KEEL_SQLITE_MISUSE, "SQLite batch scan requires a reset statement and a matching schema");
    return begin_rows(stmt);
}

static int scan_batch(sqlite_statement_t* stmt, SqliteBatch* batch) {
    while (batch->rows < batch->capacity) {
        int status = step(stmt);
        if (status != KEEL_SQLITE_ROW) return status;
        if (batch->rows == 0 && batch->count != (size_t)sqlite.sqlite3_column_count(stmt->native))
            return record(stmt->db, KEEL_SQLITE_MISMATCH, "SQLite result column count changed");
        for (size_t i = 0; i < batch->count; ++i) {
            status = scan_batch_cell(stmt, batch, (int)i);
            if (status != KEEL_SQLITE_OK)
                return record(stmt->db, status, "SQLite value does not fit the batch column");
        }
        ++batch->rows;
    }
    return KEEL_SQLITE_ROW;
}

int32_t keel_sqlite_batch_publish(SqliteBatch* batch, struct ArrowSchema* schema, struct ArrowArray* array) {
    if (!batch->rows) return 0;
    for (size_t i = 0; i < batch->count; ++i) {
        SqliteBatchColumn* col = &batch->columns[i];
        bool view = col->kind >= BATCH_TEXT;
        col->buffers[0] = col->validity;
        col->buffers[1] = col->values;
        col->buffers[2] = col->payload;
        col->buffers[3] = &col->payload_len;
        col->array = (struct ArrowArray){.length = (int64_t)batch->rows, .null_count = col->null_count,
            .n_buffers = view ? (col->payload ? 4 : 3) : 2, .buffers = col->buffers,
            .release = batch_child_release};
    }
    *schema = (struct ArrowSchema){.format = "+s", .n_children = (int64_t)batch->count,
        .children = batch->schemas, .release = batch_schema_release};
    *array = (struct ArrowArray){.length = (int64_t)batch->rows, .n_children = (int64_t)batch->count,
        .n_buffers = 1, .buffers = &batch->root_buffer, .children = batch->arrays,
        .release = batch_array_release, .private_data = batch};
    return 1;
}

static int bind_batch_text(sqlite_statement_t* stmt, int64_t index, int64_t bytes) {
    sqlite_db_t* db = stmt->db;
    if (!valid_index(stmt, index)) return KEEL_SQLITE_RANGE;
    int64_t len = keel_bytes_len(bytes);
    if (len > INT_MAX) return record(db, KEEL_SQLITE_RANGE, "SQLite text binding exceeds INT_MAX bytes");
    if (!keel_rt_audit_allow_alloc()) return record(db, KEEL_SQLITE_NOMEM, NULL);
    return native_status(db, sqlite.sqlite3_bind_text(stmt->native, (int)index,
        len ? keel_bytes_data(bytes) : "", (int)len, SQLITE_TRANSIENT));
}

STMT_CALL(int32_t, start_batch_scan, (int64_t handle, int64_t columns), KEEL_SQLITE_CLOSED,
          start_batch_scan(stmt, columns))
STMT_CALL(int32_t, scan_batch, (int64_t handle, SqliteBatch* batch), KEEL_SQLITE_CLOSED,
          scan_batch(stmt, batch))
STMT_CALL(int32_t, bind_batch_text, (int64_t handle, int64_t index, int64_t bytes), KEEL_SQLITE_CLOSED,
          bind_batch_text(stmt, index, bytes))
