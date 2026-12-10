// Run with: cc -std=c11 -pthread tests/issues/003_blob/fs_migration.c -o /tmp/blob-migration && /tmp/blob-migration
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <stdarg.h>

static int migration_openat(int parent, const char *name, int flags, ...);
#define openat migration_openat
#include "../../../x/blob/native/fs.c"
#undef openat

static const char key[] = "legacy";
static const char record[] = ".keel-blob-object-test";
static const char old[] = "KBL1\0\0\0\0" "00000000000000000000000000000000" "old";
static const char replacement[] = "KBL2\0\0\6\0" "11111111111111111111111111111111" "legacynew";
static int migrating_root = -1;
static const char *legacy_path;
static bool migrated;
static int relocating_root = -1;
static int outside_root = -1;
static bool no_space;

static int migration_openat(int parent, const char *name, int flags, ...) {
    if (flags & O_CREAT) {
        if (no_space) {
            errno = ENOSPC;
            return -1;
        }
        va_list args;
        va_start(args, flags);
        int mode = va_arg(args, int);
        va_end(args);
        return openat(parent, name, flags, mode);
    }
    int fd = openat(parent, name, flags);
    if (!migrated && parent == migrating_root && strcmp(name, record) == 0) {
        assert(fd < 0 && errno == ENOENT);
        // Publish while the reader still has the initial ENOENT, then move
        // the legacy entry before the reader can look for it.
        assert(renameat(parent, "stage", parent, record) == 0);
        assert(renameat(parent, legacy_path, parent, "moved") == 0);
        migrated = true;
        errno = ENOENT;
    }
    if (fd >= 0 && relocating_root >= 0 && (flags & O_DIRECTORY) && strcmp(name, key) == 0) {
        // Move the legacy directory after the mutation has obtained its fd.
        assert(renameat(relocating_root, key, outside_root, key) == 0);
        relocating_root = -1;
    }
    return fd;
}

static void write_fixture(int root, const char *path, const char *contents, size_t length) {
    int fd = openat(root, path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0);
    assert(write(fd, contents, length) == (ssize_t)length);
    assert(close(fd) == 0);
}

static void verify_replacement(bool move_directory) {
    char path[] = "/tmp/keel-blob-migration.XXXXXX";
    assert(mkdtemp(path));
    int root = open(path, O_RDONLY | O_DIRECTORY);
    assert(root >= 0);
    assert(mkdirat(root, key, 0700) == 0);
    write_fixture(root, "legacy/.keel-blob-data", old, sizeof(old) - 1);
    write_fixture(root, "stage", replacement, sizeof(replacement) - 1);

    int64_t snapshot = open_snapshot(root, NULL, key, record, NULL);
    assert(snapshot >= 0);
    keel_blob_fs_close_snapshot(snapshot);
    migrating_root = root;
    legacy_path = move_directory ? key : "legacy/.keel-blob-data";
    migrated = false;
    snapshot = open_snapshot(root, NULL, key, record, NULL);
    assert(migrated);
    assert(snapshot >= 0);
    blob_file *file = (blob_file *)(intptr_t)snapshot;
    uint8_t out[3];
    assert(file->size == sizeof(out));
    assert(read_at((int)file->fd, file->start, out, sizeof(out), NULL) == sizeof(out));
    assert(memcmp(out, "new", sizeof(out)) == 0);
    keel_blob_fs_close_snapshot(snapshot);
    migrating_root = -1;

    // Records written before the shadow bit still need to mask a legacy copy.
    assert(renameat(root, "moved", root, legacy_path) == 0);
    assert(keel_blob_fs_delete(root, key, record) == 0);
    assert(open_snapshot(root, NULL, key, record, NULL) == BLOB_NOT_FOUND);
    assert(unlinkat(root, record, 0) == 0);
    assert(unlinkat(root, "legacy/.keel-blob-data", 0) == 0);
    assert(unlinkat(root, key, AT_REMOVEDIR) == 0);
    assert(close(root) == 0);
    assert(rmdir(path) == 0);
}

static void verify_relocation(bool publish) {
    char path[] = "/tmp/keel-blob-root.XXXXXX";
    char outside[] = "/tmp/keel-blob-outside.XXXXXX";
    assert(mkdtemp(path));
    assert(mkdtemp(outside));
    int root = open(path, O_RDONLY | O_DIRECTORY);
    assert(root >= 0);
    outside_root = open(outside, O_RDONLY | O_DIRECTORY);
    assert(outside_root >= 0);
    assert(mkdirat(root, key, 0700) == 0);
    write_fixture(root, "legacy/.keel-blob-data", old, sizeof(old) - 1);

    relocating_root = root;
    if (publish) {
        int64_t stage = keel_blob_fs_stage(root, key, record, NULL, 0);
        assert(stage >= 0);
        assert(keel_blob_fs_append(stage, (const uint8_t *)"new", 3) == 0);
        assert(keel_blob_fs_publish(stage, false, (const uint8_t *)old + 8, ETAG_BYTES) == 0);
        keel_blob_fs_abort(stage);

        // Another write must retain the shadow while the legacy directory is away.
        stage = keel_blob_fs_stage(root, key, record, NULL, 0);
        assert(stage >= 0);
        assert(keel_blob_fs_append(stage, (const uint8_t *)"newer", 5) == 0);
        assert(keel_blob_fs_publish(stage, false, NULL, -1) == 0);
        keel_blob_fs_abort(stage);

        no_space = true;
        assert(keel_blob_fs_delete(root, key, record) == BLOB_CORRUPT);
        no_space = false;
        blob_file published = open_record(root, record, key, NULL);
        assert(published.fd >= 0 && !published.root_only && published.size == 5);
        assert(close((int)published.fd) == 0);
    }
    assert(keel_blob_fs_delete(root, key, record) == 0);
    assert(relocating_root == -1);
    int64_t untouched = open_snapshot(outside_root, NULL, key, record, NULL);
    assert(untouched >= 0);
    keel_blob_fs_close_snapshot(untouched);

    assert(renameat(outside_root, key, root, key) == 0);
    assert(open_snapshot(root, NULL, key, record, NULL) == BLOB_NOT_FOUND);
    assert(unlinkat(root, record, 0) == 0);
    assert(unlinkat(root, "legacy/.keel-blob-data", 0) == 0);
    assert(unlinkat(root, key, AT_REMOVEDIR) == 0);
    assert(close(root) == 0);
    assert(close(outside_root) == 0);
    assert(rmdir(path) == 0);
    assert(rmdir(outside) == 0);
}

static void verify_delete_with_hidden_legacy(bool move_directory) {
    char path[] = "/tmp/keel-blob-hidden-legacy.XXXXXX";
    assert(mkdtemp(path));
    int root = open(path, O_RDONLY | O_DIRECTORY);
    assert(root >= 0);
    assert(mkdirat(root, key, 0700) == 0);
    write_fixture(root, "legacy/.keel-blob-data", old, sizeof(old) - 1);
    write_fixture(root, record, replacement, sizeof(replacement) - 1);
    const char *hidden = move_directory ? key : "legacy/.keel-blob-data";
    assert(renameat(root, hidden, root, "moved") == 0);

    if (move_directory) {
        // A full disk must leave the unflagged record in place.
        no_space = true;
        int64_t result = keel_blob_fs_delete(root, key, record);
        no_space = false;
        assert(result == BLOB_CORRUPT);
        blob_file current = open_record(root, record, key, NULL);
        assert(current.fd >= 0 && !current.deleted && current.size == 3);
        assert(close((int)current.fd) == 0);

        // Replacing an older record while legacy is absent must retain its shadow.
        int64_t stage = keel_blob_fs_stage(root, key, record, NULL, 0);
        assert(stage >= 0);
        assert(keel_blob_fs_publish(stage, false, NULL, -1) == 0);
        keel_blob_fs_abort(stage);
    }
    assert(keel_blob_fs_delete(root, key, record) == 0);
    assert(renameat(root, "moved", root, hidden) == 0);
    assert(open_snapshot(root, NULL, key, record, NULL) == BLOB_NOT_FOUND);
    assert(unlinkat(root, record, 0) == 0);
    assert(unlinkat(root, "legacy/.keel-blob-data", 0) == 0);
    assert(unlinkat(root, key, AT_REMOVEDIR) == 0);
    assert(close(root) == 0);
    assert(rmdir(path) == 0);
}

static void verify_delete_without_space(bool empty_legacy_dir) {
    char path[] = "/tmp/keel-blob-full.XXXXXX";
    assert(mkdtemp(path));
    int root = open(path, O_RDONLY | O_DIRECTORY);
    assert(root >= 0);
    if (empty_legacy_dir) assert(mkdirat(root, key, 0700) == 0);
    int64_t stage = keel_blob_fs_stage(root, key, record, NULL, 0);
    assert(stage >= 0);
    assert(keel_blob_fs_append(stage, (const uint8_t *)"new", 3) == 0);
    assert(keel_blob_fs_publish(stage, false, NULL, -1) == 0);
    keel_blob_fs_abort(stage);
    int64_t snapshot = open_snapshot(root, NULL, key, record, NULL);
    assert(snapshot >= 0);

    no_space = true;
    assert(keel_blob_fs_stage(root, key, record, NULL, 0) == BLOB_CORRUPT);
    assert(keel_blob_fs_delete(root, key, record) == 0);
    assert(keel_blob_fs_delete(root, key, record) == 0);
    no_space = false;
    assert(!keel_blob_fs_has_record(root, record));
    assert(open_snapshot(root, NULL, key, record, NULL) == BLOB_NOT_FOUND);

    // The old inode is unlinked and its bytes remain available to existing readers.
    blob_file *file = (blob_file *)(intptr_t)snapshot;
    struct stat st;
    assert(fstat((int)file->fd, &st) == 0 && st.st_nlink == 0);
    uint8_t out[3];
    assert(read_at((int)file->fd, file->start, out, sizeof(out), NULL) == sizeof(out));
    assert(memcmp(out, "new", sizeof(out)) == 0);
    keel_blob_fs_close_snapshot(snapshot);

    if (empty_legacy_dir) assert(unlinkat(root, key, AT_REMOVEDIR) == 0);
    assert(close(root) == 0);
    assert(rmdir(path) == 0);
}

int main(void) {
    verify_replacement(false);
    verify_replacement(true);
    verify_relocation(false);
    verify_relocation(true);
    verify_delete_with_hidden_legacy(false);
    verify_delete_with_hidden_legacy(true);
    verify_delete_without_space(false);
    verify_delete_without_space(true);
}

// The fixture uses synchronous native calls to control syscall order.
bool keel_task_is_canceled(void) { return false; }
struct keel_cancel_state *keel_task_ambient_cancel(void) { return NULL; }
bool keel_cancel_is_canceled(const struct keel_cancel_state *state) { return state != NULL; }
int32_t keel_crypto_random_bytes(uint8_t *out, size_t count) { memset(out, 0, count); return 0; }
int64_t keel_sync_completion_create(void) { abort(); }
void keel_sync_completion_complete(int64_t completion) { (void)completion; abort(); }
int64_t keel_sync_completion_wait(int64_t completion) { (void)completion; abort(); }
void keel_sync_completion_destroy(int64_t completion) { (void)completion; abort(); }
char *keel_bytes_data(int64_t handle) { (void)handle; abort(); }
int64_t keel_bytes_len(int64_t handle) { (void)handle; abort(); }
void keel_bytes_destroy(int64_t handle) { (void)handle; abort(); }
