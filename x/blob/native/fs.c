#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

extern int32_t keel_crypto_random_bytes(uint8_t *out, size_t count);
struct keel_cancel_state;
extern bool keel_task_is_canceled(void);
extern struct keel_cancel_state *keel_task_ambient_cancel(void);
extern bool keel_cancel_is_canceled(const struct keel_cancel_state *state);
extern int64_t keel_sync_completion_create(void);
extern void keel_sync_completion_complete(int64_t completion);
extern int64_t keel_sync_completion_wait(int64_t completion);
extern void keel_sync_completion_destroy(int64_t completion);

enum {
    BLOB_NOT_FOUND = -1,
    BLOB_PRECONDITION = -2,
    BLOB_DENIED = -3,
    BLOB_CORRUPT = -4,
    BLOB_CANCELED = -5,
    BLOB_LOCK_BUSY = -6,
    BLOB_READ_BUSY = -7,
    BLOB_TIMED_OUT = -8,
    MAX_READ_WORKERS_PER_ROOT = 64,
    WAIT_OK = 1,
    WAIT_CANCELED = 2,
    WAIT_TIMED_OUT = 3,
    ETAG_BYTES = 32,
    HEADER_BYTES = 8 + ETAG_BYTES,
    KEY_LENGTH_HIGH_BYTE = 7,
    ROOT_ONLY_BIT = 0x40,
    LEGACY_SHADOW_BIT = 0x80,
    MAX_TYPE_BYTES = 65535,
    MAX_KEY_BYTES = 4095,
    CHUNK_BYTES = 4096,
};

static const char object_name[] = ".keel-blob-data";
static const char record_prefix[] = ".keel-blob-object-";
static const uint8_t legacy_magic[] = {'K', 'B', 'L', '1'};
static const uint8_t magic[] = {'K', 'B', 'L', '2'};
static const uint8_t tombstone_magic[] = {'K', 'B', 'D', '2'};

typedef struct blob_read_slots {
    dev_t device;
    ino_t inode;
    int anchor;
    unsigned refs;
    unsigned workers;
    struct blob_read_slots *next;
} blob_read_slots;

// Protects the root registry and its counters. Never held across filesystem I/O.
static pthread_mutex_t read_slots_lock = PTHREAD_MUTEX_INITIALIZER;
static blob_read_slots *read_slots_by_root;

typedef struct {
    int64_t fd;
    int64_t start;
    int64_t size;
    size_t key_length;
    uint8_t etag[ETAG_BYTES];
    bool deleted;
    bool root_only;
    blob_read_slots *slots;
} blob_file;

typedef struct {
    int root;
    int fd;
    char *key;
    char *destination;
    char name[sizeof(".keel-blob-stage-") + ETAG_BYTES];
    uint8_t etag[ETAG_BYTES];
} blob_stage;

typedef struct {
    atomic_uint refs;
    atomic_bool abandoned;
    int64_t done;
    int fd;
    char *key;
    char *name;
    uint8_t *raw_buf;
    int64_t offset;
    int64_t count;
    int64_t result;
    blob_read_slots *slots;
} blob_read_job;

uintptr_t keel_blob_alloc_state(int64_t size) {
    if (size <= 0) return 0;
    return (uintptr_t)calloc(1, (size_t)size);
}

void keel_blob_free_state(uintptr_t addr) {
    free((void *)addr);
}

static int map_error(int error) {
    switch (error) {
        case ENOENT: return BLOB_NOT_FOUND;
        case EPERM: case EACCES: case EROFS: case ELOOP: case ENOTDIR:
        case ENAMETOOLONG: return BLOB_DENIED;
        default: return BLOB_CORRUPT;
    }
}

static bool blob_canceled(void) {
    return keel_task_is_canceled() || keel_cancel_is_canceled(keel_task_ambient_cancel());
}

static int make_etag(uint8_t out[ETAG_BYTES]) {
    static const char digits[] = "0123456789abcdef";
    uint8_t random[ETAG_BYTES / 2];
    if (keel_crypto_random_bytes(random, sizeof(random)) != 0) return BLOB_CORRUPT;
    for (size_t i = 0; i < sizeof(random); ++i) {
        out[2 * i] = (uint8_t)digits[random[i] >> 4];
        out[2 * i + 1] = (uint8_t)digits[random[i] & 15];
    }
    return 0;
}

static bool read_canceled(const atomic_bool *abandoned) {
    return abandoned ? atomic_load_explicit(abandoned, memory_order_relaxed) : blob_canceled();
}

static int64_t read_at(int fd, int64_t offset, uint8_t *out, int64_t count,
                       const atomic_bool *abandoned) {
    int64_t done = 0;
    while (done < count) {
        if (read_canceled(abandoned)) return BLOB_CANCELED;
        size_t request = (uint64_t)(count - done) > (1U << 20)
            ? (1U << 20) : (size_t)(count - done);
        ssize_t n = pread(fd, out + done, request, (off_t)(offset + done));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return map_error(errno);
        if (n == 0) break;
        done += n;
    }
    return done;
}

static int write_all(int fd, const uint8_t *data, int64_t count) {
    int64_t done = 0;
    while (done < count) {
        if (blob_canceled()) return BLOB_CANCELED;
        size_t request = (uint64_t)(count - done) > (1U << 20)
            ? (1U << 20) : (size_t)(count - done);
        ssize_t n = write(fd, data + done, request);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return map_error(errno);
        if (n == 0) return BLOB_CORRUPT;
        done += n;
    }
    return 0;
}

static int open_directory(int parent, const char *component) {
    int fd = openat(parent, component, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    return fd < 0 ? map_error(errno) : fd;
}

int64_t keel_blob_fs_open_dir(int64_t parent, const char *name);

// Legacy names must match the bytes in the directory entry even on volumes
// that fold case or normalize Unicode during path lookup.
static int open_legacy_component(int parent, const char *name) {
    struct stat st;
    if (fstatat(parent, name, &st, AT_SYMLINK_NOFOLLOW) != 0) return map_error(errno);
    int64_t handle = keel_blob_fs_open_dir(parent, ".");
    if (handle < 0) return (int)handle;
    DIR *dir = (DIR *)(intptr_t)handle;
    int fd = BLOB_NOT_FOUND;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno != 0) fd = map_error(errno);
            break;
        }
        if (strcmp(entry->d_name, name) == 0) {
            fd = open_directory(parent, name);
            break;
        }
    }
    closedir(dir);
    return fd;
}

static int open_legacy_key(int root, const char *key, const atomic_bool *abandoned) {
    int fd = open_directory(root, ".");
    while (fd >= 0 && *key != '\0') {
        if (read_canceled(abandoned)) {
            close(fd);
            return BLOB_CANCELED;
        }
        const char *slash = strchr(key, '/');
        size_t length = slash ? (size_t)(slash - key) : strlen(key);
        char name[256];
        if (length == 0 || length >= sizeof(name)) {
            close(fd);
            return BLOB_DENIED;
        }
        memcpy(name, key, length);
        name[length] = '\0';
        int child = open_legacy_component(fd, name);
        close(fd);
        fd = child;
        if (!slash) break;
        key = slash + 1;
    }
    return fd;
}

static blob_file open_object(int parent, const char *name, bool legacy, const atomic_bool *abandoned) {
    blob_file file = {0};
    int fd = openat(parent, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        file.fd = map_error(errno);
        return file;
    }
    struct stat st;
    uint8_t header[HEADER_BYTES];
    if (fstat(fd, &st) < 0) {
        file.fd = map_error(errno);
    } else if (!S_ISREG(st.st_mode) || st.st_nlink > 1) {
        file.fd = BLOB_DENIED;
    } else {
        int64_t count = read_at(fd, 0, header, HEADER_BYTES, abandoned);
        const uint8_t *version = legacy ? legacy_magic : magic;
        bool deleted = !legacy && count == HEADER_BYTES &&
            memcmp(header, tombstone_magic, sizeof(tombstone_magic)) == 0;
        if (count != HEADER_BYTES || (!deleted && memcmp(header, version, sizeof(magic)) != 0)) {
            file.fd = count < 0 ? count : BLOB_CORRUPT;
            close(fd);
            return file;
        }
        size_t length = (size_t)header[4] | ((size_t)header[5] << 8);
        uint8_t key_high = header[KEY_LENGTH_HIGH_BYTE];
        bool root_only = !legacy &&
            (key_high & (ROOT_ONLY_BIT | LEGACY_SHADOW_BIT)) == ROOT_ONLY_BIT;
        if (!legacy) key_high &= ~(ROOT_ONLY_BIT | LEGACY_SHADOW_BIT);
        size_t key_length = (size_t)header[6] | ((size_t)key_high << 8);
        int64_t start = HEADER_BYTES + (int64_t)(key_length + length);
        if ((legacy ? key_length == 0 : key_length > 0 && key_length <= MAX_KEY_BYTES) &&
            st.st_size >= start && (!deleted || (length == 0 && st.st_size == start))) {
            file.fd = fd;
            file.start = start;
            file.size = st.st_size - start;
            file.key_length = key_length;
            memcpy(file.etag, header + 8, ETAG_BYTES);
            file.deleted = deleted;
            file.root_only = root_only;
            return file;
        }
        file.fd = BLOB_CORRUPT;
    }
    close(fd);
    return file;
}

int64_t keel_blob_fs_open(const char *root) {
    return open_directory(AT_FDCWD, root);
}

void keel_blob_fs_close(int64_t fd) { close((int)fd); }

int64_t keel_blob_fs_dup_root(int64_t root) { return open_directory((int)root, "."); }

int64_t keel_blob_fs_acquire_read_slots(int64_t root) {
    struct stat st;
    if (fstat((int)root, &st) != 0) return map_error(errno);
    pthread_mutex_lock(&read_slots_lock);
    blob_read_slots *slots = read_slots_by_root;
    while (slots && (slots->device != st.st_dev || slots->inode != st.st_ino))
        slots = slots->next;
    if (!slots) {
        slots = calloc(1, sizeof(*slots));
        if (!slots) {
            pthread_mutex_unlock(&read_slots_lock);
            return BLOB_CORRUPT;
        }
        // Retain the directory identity while snapshots or abandoned jobs
        // survive their FsBlob handles, so the inode cannot be reused.
        slots->anchor = fcntl((int)root, F_DUPFD_CLOEXEC, 0);
        if (slots->anchor < 0) {
            free(slots);
            pthread_mutex_unlock(&read_slots_lock);
            return BLOB_CORRUPT;
        }
        slots->device = st.st_dev;
        slots->inode = st.st_ino;
        slots->next = read_slots_by_root;
        read_slots_by_root = slots;
    }
    slots->refs++;
    pthread_mutex_unlock(&read_slots_lock);
    return (int64_t)(intptr_t)slots;
}

static void retain_read_slots(blob_read_slots *slots) {
    pthread_mutex_lock(&read_slots_lock);
    slots->refs++;
    pthread_mutex_unlock(&read_slots_lock);
}

static void release_read_slots(blob_read_slots *slots) {
    pthread_mutex_lock(&read_slots_lock);
    if (--slots->refs != 0) {
        pthread_mutex_unlock(&read_slots_lock);
        return;
    }
    blob_read_slots **entry = &read_slots_by_root;
    while (*entry != slots) entry = &(*entry)->next;
    *entry = slots->next;
    pthread_mutex_unlock(&read_slots_lock);
    close(slots->anchor);
    free(slots);
}

void keel_blob_fs_release_read_slots(int64_t handle) {
    release_read_slots((blob_read_slots *)(intptr_t)handle);
}

static bool reserve_read_worker(blob_read_slots *slots) {
    pthread_mutex_lock(&read_slots_lock);
    bool available = slots->workers < MAX_READ_WORKERS_PER_ROOT;
    if (available) slots->workers++;
    pthread_mutex_unlock(&read_slots_lock);
    return available;
}

static void release_read_worker(blob_read_slots *slots) {
    pthread_mutex_lock(&read_slots_lock);
    slots->workers--;
    pthread_mutex_unlock(&read_slots_lock);
}

static int64_t snapshot_handle(blob_file file, blob_read_slots *slots) {
    if (file.fd < 0) return file.fd;
    if (file.deleted) {
        close((int)file.fd);
        return BLOB_NOT_FOUND;
    }
    blob_file *snapshot = malloc(sizeof(*snapshot));
    if (!snapshot) {
        close((int)file.fd);
        return BLOB_CORRUPT;
    }
    *snapshot = file;
    snapshot->slots = slots;
    if (slots) retain_read_slots(slots);
    return (int64_t)(intptr_t)snapshot;
}

void keel_blob_fs_close_snapshot(int64_t handle) {
    blob_file *file = (blob_file *)(intptr_t)handle;
    close((int)file->fd);
    if (file->slots) release_read_slots(file->slots);
    free(file);
}

int64_t keel_blob_fs_file_start(int64_t handle) {
    return ((blob_file *)(intptr_t)handle)->start;
}

int64_t keel_blob_fs_file_size(int64_t handle) {
    return ((blob_file *)(intptr_t)handle)->size;
}

int64_t keel_blob_fs_file_key_size(int64_t handle) {
    return (int64_t)((blob_file *)(intptr_t)handle)->key_length;
}

void keel_blob_fs_file_etag(int64_t handle, uint8_t *out) {
    memcpy(out, ((blob_file *)(intptr_t)handle)->etag, ETAG_BYTES);
}

int64_t keel_blob_fs_dir_file(int64_t parent) {
    return snapshot_handle(open_object((int)parent, object_name, true, NULL), NULL);
}

static blob_file open_record(int root, const char *name, const char *key,
                             const atomic_bool *abandoned) {
    blob_file file = open_object(root, name, false, abandoned);
    if (file.fd < 0) return file;
    uint8_t stored[MAX_KEY_BYTES];
    int64_t count = read_at((int)file.fd, HEADER_BYTES, stored, (int64_t)file.key_length, abandoned);
    if (count != (int64_t)file.key_length ||
        strlen(key) != file.key_length || memcmp(stored, key, file.key_length) != 0) {
        close((int)file.fd);
        file.fd = count < 0 ? count : BLOB_CORRUPT;
    }
    return file;
}

static int64_t open_snapshot(int root, blob_read_slots *slots, const char *key, const char *name,
                             const atomic_bool *abandoned) {
    blob_file file = open_record(root, name, key, abandoned);
    if (file.fd != BLOB_NOT_FOUND) return snapshot_handle(file, slots);
    int parent = open_legacy_key(root, key, abandoned);
    if (parent >= 0) {
        file = open_object(parent, object_name, true, abandoned);
        close(parent);
    } else {
        file.fd = parent;
    }
    // A migration can publish the root record after the first lookup.
    if (file.fd == BLOB_NOT_FOUND) file = open_record(root, name, key, abandoned);
    return snapshot_handle(file, slots);
}

static void dispose_read_job(blob_read_job *job) {
    if (job->fd >= 0) close(job->fd);
    if (job->key && job->result >= 0) keel_blob_fs_close_snapshot(job->result);
    free(job->raw_buf);
    if (job->done) keel_sync_completion_destroy(job->done);
    release_read_slots(job->slots);
    free(job->key);
    free(job->name);
    free(job);
}

static void release_read_job(blob_read_job *job) {
    if (atomic_fetch_sub_explicit(&job->refs, 1, memory_order_acq_rel) == 1)
        dispose_read_job(job);
}

static void *run_read_job(void *arg) {
    blob_read_job *job = arg;
    if (job->key) {
        job->result = open_snapshot(job->fd, job->slots, job->key, job->name, &job->abandoned);
    } else {
        job->result = read_at(job->fd, job->offset, job->raw_buf,
                              job->count, &job->abandoned);
    }
    close(job->fd);
    job->fd = -1;
    release_read_worker(job->slots);
    keel_sync_completion_complete(job->done);
    release_read_job(job);
    return NULL;
}

static blob_read_job *create_read_job(int fd, blob_read_slots *slots) {
    blob_read_job *job = calloc(1, sizeof(*job));
    if (!job) return NULL;
    retain_read_slots(slots);
    job->slots = slots;
    job->result = BLOB_CANCELED;
    job->fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (job->fd >= 0) job->done = keel_sync_completion_create();
    if (!job->done) {
        dispose_read_job(job);
        return NULL;
    }
    atomic_init(&job->refs, 2);
    atomic_init(&job->abandoned, false);
    return job;
}

// The worker owns a duplicate descriptor and all memory used by its syscalls.
// Canceling a wait drops the caller's reference. The worker can finish and
// release the request even after the policy, reader, or root has been closed.
static int64_t await_read_job(blob_read_job *job, uint8_t *out) {
    int64_t result = BLOB_CANCELED;
    if (blob_canceled()) {
        dispose_read_job(job);
        return result;
    }
    if (reserve_read_worker(job->slots)) {
        pthread_attr_t attrs;
        int error = pthread_attr_init(&attrs);
        if (error == 0) {
            error = pthread_attr_setdetachstate(&attrs, PTHREAD_CREATE_DETACHED);
            pthread_t thread;
            if (error == 0) error = pthread_create(&thread, &attrs, run_read_job, job);
            pthread_attr_destroy(&attrs);
        }
        if (error == 0) {
            int64_t status = keel_sync_completion_wait(job->done);
            if (status == WAIT_OK && !blob_canceled()) {
                result = job->result;
                if (result >= 0) {
                    if (out && job->raw_buf && result > 0) {
                        memcpy(out, job->raw_buf, (size_t)result);
                    }
                    job->result = BLOB_CANCELED;
                }
            } else {
                atomic_store_explicit(&job->abandoned, true, memory_order_relaxed);
                if (status == WAIT_TIMED_OUT) result = BLOB_TIMED_OUT;
                else if (status != WAIT_CANCELED && status != WAIT_OK) result = BLOB_CORRUPT;
            }
            release_read_job(job);
            return result;
        }
        result = error == EAGAIN ? BLOB_READ_BUSY : BLOB_CORRUPT;
        release_read_worker(job->slots);
    } else {
        result = BLOB_READ_BUSY;
    }
    dispose_read_job(job);
    return result;
}

int64_t keel_blob_fs_file(int64_t root, int64_t slots, const char *key, const char *name) {
    blob_read_job *job = create_read_job((int)root, (blob_read_slots *)(intptr_t)slots);
    if (!job) return BLOB_CORRUPT;
    job->key = strdup(key);
    job->name = strdup(name);
    if (!job->key || !job->name) {
        dispose_read_job(job);
        return BLOB_CORRUPT;
    }
    return await_read_job(job, NULL);
}

// Reads into a worker-owned buffer and copies to caller-owned `out` only on success.
int64_t keel_blob_fs_read(int64_t handle, int64_t offset, uint8_t *out, int64_t count) {
    if (count < 0) return BLOB_CORRUPT;
    if (count == 0) return 0;
    const blob_file *file = (const blob_file *)(intptr_t)handle;
    blob_read_job *job = create_read_job((int)file->fd, file->slots);
    if (!job) {
        return BLOB_CORRUPT;
    }
    job->raw_buf = (uint8_t *)malloc((size_t)count);
    if (!job->raw_buf) {
        dispose_read_job(job);
        return BLOB_CORRUPT;
    }
    job->offset = offset;
    job->count = count;
    return await_read_job(job, out);
}

// The calling task retains the initialized destination for this bounded read.
int64_t keel_blob_fs_read_chunk_into(int64_t handle, int64_t offset, uint8_t *dst,
                                    int64_t length, int64_t start, int64_t count) {
    if (start < 0 || count < 0 || count > CHUNK_BYTES ||
        start > length || count > length - start) {
        return BLOB_CORRUPT;
    }
    if (count == 0) return 0;
    const blob_file *file = (const blob_file *)(intptr_t)handle;
    return read_at((int)file->fd, offset, dst + start, count, NULL);
}

static void dispose_stage(blob_stage *stage) {
    if (stage->name[0] != '\0') unlinkat(stage->root, stage->name, 0);
    if (stage->fd >= 0) close(stage->fd);
    close(stage->root);
    free(stage->key);
    free(stage->destination);
    free(stage);
}

static int64_t create_stage(int root, const char *key, const char *destination,
                            const uint8_t *type, int64_t length, const uint8_t *version) {
    if (length < 0 || length > MAX_TYPE_BYTES) return BLOB_CORRUPT;
    size_t key_length = strlen(key);
    if (key_length == 0 || key_length > MAX_KEY_BYTES) return BLOB_DENIED;
    int anchor = open_directory(root, ".");
    if (anchor < 0) return anchor;
    blob_stage *stage = calloc(1, sizeof(*stage));
    if (!stage) {
        close(anchor);
        return BLOB_CORRUPT;
    }
    stage->root = anchor;
    stage->fd = -1;
    stage->key = strdup(key);
    stage->destination = strdup(destination);
    int status = stage->key && stage->destination ? make_etag(stage->etag) : BLOB_CORRUPT;
    if (status == 0) {
        snprintf(stage->name, sizeof(stage->name), ".keel-blob-stage-%.*s", ETAG_BYTES, stage->etag);
        stage->fd = openat(anchor, stage->name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (stage->fd < 0) {
            status = map_error(errno);
            stage->name[0] = '\0';
        }
    }
    if (status == 0) {
        uint8_t header[HEADER_BYTES] = {0};
        memcpy(header, version, sizeof(magic));
        header[4] = (uint8_t)length;
        header[5] = (uint8_t)(length >> 8);
        header[6] = (uint8_t)key_length;
        header[KEY_LENGTH_HIGH_BYTE] = (uint8_t)(key_length >> 8);
        memcpy(header + 8, stage->etag, ETAG_BYTES);
        status = write_all(stage->fd, header, HEADER_BYTES);
    }
    if (status == 0) status = write_all(stage->fd, (const uint8_t *)key, (int64_t)key_length);
    if (status == 0) status = write_all(stage->fd, type, length);
    if (status == 0) return (int64_t)(intptr_t)stage;
    dispose_stage(stage);
    return status;
}

int64_t keel_blob_fs_stage(int64_t root, const char *key, const char *destination,
                           const uint8_t *type, int64_t length) {
    return create_stage((int)root, key, destination, type, length, magic);
}

int64_t keel_blob_fs_append(int64_t handle, const uint8_t *part, int64_t length) {
    blob_stage *stage = (blob_stage *)(intptr_t)handle;
    return write_all(stage->fd, part, length);
}

void keel_blob_fs_abort(int64_t handle) { dispose_stage((blob_stage *)(intptr_t)handle); }

void keel_blob_fs_stage_etag(int64_t handle, uint8_t *out) {
    blob_stage *stage = (blob_stage *)(intptr_t)handle;
    memcpy(out, stage->etag, ETAG_BYTES);
}

int64_t keel_blob_fs_try_lock(int64_t fd) {
    for (;;) {
        if (blob_canceled()) return BLOB_CANCELED;
        if (flock((int)fd, LOCK_EX | LOCK_NB) == 0) return 0;
        if (errno == EWOULDBLOCK || errno == EAGAIN) return BLOB_LOCK_BUSY;
        if (errno != EINTR) return map_error(errno);
    }
}

void keel_blob_fs_unlock(int64_t fd) { flock((int)fd, LOCK_UN); }

int64_t keel_blob_fs_stage_root(int64_t handle) {
    return ((blob_stage *)(intptr_t)handle)->root;
}

int64_t keel_blob_fs_stage_sync(int64_t handle) {
    blob_stage *stage = (blob_stage *)(intptr_t)handle;
    if (blob_canceled()) return BLOB_CANCELED;
    return fsync(stage->fd) == 0 ? 0 : map_error(errno);
}

static int compare_tag(blob_file file, bool create_only, const uint8_t *expected, int64_t length) {
    if (file.fd == BLOB_NOT_FOUND) return length >= 0 ? BLOB_PRECONDITION : 0;
    if (file.fd < 0) return (int)file.fd;
    close((int)file.fd);
    if (file.deleted) return length >= 0 ? BLOB_PRECONDITION : 0;
    if (create_only) return BLOB_PRECONDITION;
    if (length < 0) return 0;
    return length == ETAG_BYTES && memcmp(file.etag, expected, ETAG_BYTES) == 0 ? 0 : BLOB_PRECONDITION;
}

static int check_legacy(int root, const char *key, bool create_only, const uint8_t *expected, int64_t length) {
    int parent = open_legacy_key(root, key, NULL);
    if (parent < 0) return parent;
    int status = 0;
    struct stat st;
    if (fstatat(parent, object_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        status = map_error(errno);
    } else if (!S_ISREG(st.st_mode) || st.st_nlink > 1) {
        status = BLOB_DENIED;
    } else if (create_only) {
        status = BLOB_PRECONDITION;
    } else if (length >= 0) {
        status = compare_tag(open_object(parent, object_name, true, NULL), false, expected, length);
    }
    close(parent);
    return status;
}

static int publish_stage(blob_stage *stage) {
    if (blob_canceled()) return BLOB_CANCELED;
    if (renameat(stage->root, stage->name, stage->root, stage->destination) != 0)
        return map_error(errno);
    stage->name[0] = '\0';
    return 0;
}

static int mark_record_origin(blob_stage *stage, bool root_only) {
    // The upper bits are available because keys are limited to 4095 bytes.
    uint8_t key_high = (uint8_t)(strlen(stage->key) >> 8);
    key_high |= root_only ? ROOT_ONLY_BIT : LEGACY_SHADOW_BIT;
    for (;;) {
        if (blob_canceled()) return BLOB_CANCELED;
        ssize_t count = pwrite(stage->fd, &key_high, 1, KEY_LENGTH_HIGH_BYTE);
        if (count == 1) return 0;
        if (count < 0 && errno == EINTR) continue;
        return count < 0 ? map_error(errno) : BLOB_CORRUPT;
    }
}

int64_t keel_blob_fs_publish(int64_t handle, bool create_only, const uint8_t *expected, int64_t length) {
    blob_stage *stage = (blob_stage *)(intptr_t)handle;
    if (blob_canceled()) return BLOB_CANCELED;
    int root = stage->root;
    blob_file current = open_record(root, stage->destination, stage->key, NULL);
    bool root_only = current.root_only && !current.deleted;
    int status;
    if (current.fd == BLOB_NOT_FOUND) {
        status = check_legacy(root, stage->key, create_only, expected, length);
        if (status == BLOB_NOT_FOUND) {
            root_only = true;
            status = length >= 0 ? BLOB_PRECONDITION : 0;
        }
    } else {
        status = compare_tag(current, create_only, expected, length);
    }
    if (blob_canceled()) return BLOB_CANCELED;
    // Rewrites preserve provenance, including the possible legacy backing of
    // older unflagged records and tombstones.
    if (status == 0) {
        status = mark_record_origin(stage, root_only);
        if (status == 0) status = (int)keel_blob_fs_stage_sync(handle);
    }
    return status == 0 ? publish_stage(stage) : status;
}

int64_t keel_blob_fs_delete(int64_t root, const char *key, const char *name) {
    if (blob_canceled()) return BLOB_CANCELED;
    int parent = (int)root;
    blob_file current = open_record(parent, name, key, NULL);
    int status = compare_tag(current, false, NULL, -1);
    if (blob_canceled()) return BLOB_CANCELED;
    if (status < 0 || current.deleted) return status;

    if (current.fd == BLOB_NOT_FOUND || current.root_only) {
        int legacy = check_legacy(parent, key, false, NULL, -1);
        if (blob_canceled()) return BLOB_CANCELED;
        if (legacy == BLOB_NOT_FOUND) {
            // Free a root-only record without staging a replacement.
            if (current.fd == BLOB_NOT_FOUND || unlinkat(parent, name, 0) == 0 || errno == ENOENT)
                return 0;
            return map_error(errno);
        }
        if (legacy < 0 && current.fd == BLOB_NOT_FOUND) return legacy;
    }

    // Keep the shadow at the root when a legacy record may still reappear.
    int64_t marker = create_stage(parent, key, name, NULL, 0, tombstone_magic);
    if (marker < 0) return marker;
    int64_t result = keel_blob_fs_stage_sync(marker);
    if (result == 0) result = publish_stage((blob_stage *)(intptr_t)marker);
    keel_blob_fs_abort(marker);
    return result;
}

bool keel_blob_fs_has_record(int64_t root, const char *name) {
    // Both live records and tombstones shadow the legacy entry during listing.
    struct stat st;
    return fstatat((int)root, name, &st, AT_SYMLINK_NOFOLLOW) == 0;
}

int64_t keel_blob_fs_record_file(int64_t root, int64_t slots, const char *name) {
    return snapshot_handle(open_object((int)root, name, false, NULL),
                           (blob_read_slots *)(intptr_t)slots);
}

int64_t keel_blob_fs_open_dir(int64_t parent, const char *name) {
    int fd = open_directory((int)parent, name);
    if (fd < 0) return fd;
    DIR *dir = fdopendir(fd);
    if (dir) return (int64_t)(intptr_t)dir;
    int result = map_error(errno);
    close(fd);
    return result;
}

int64_t keel_blob_fs_dir_fd(int64_t dir) { return dirfd((DIR *)(intptr_t)dir); }
void keel_blob_fs_close_dir(int64_t dir) { closedir((DIR *)(intptr_t)dir); }

int64_t keel_blob_fs_next_record(int64_t handle, uint8_t *out) {
    DIR *dir = (DIR *)(intptr_t)handle;
    const size_t prefix_length = sizeof(record_prefix) - 1;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) return errno == 0 ? 0 : map_error(errno);
        const char *name = entry->d_name;
        if (strncmp(name, record_prefix, prefix_length) != 0 ||
            strlen(name + prefix_length) != 64 ||
            strspn(name + prefix_length, "0123456789abcdef") != 64) continue;
        memcpy(out, name, prefix_length + 64);
        return (int64_t)(prefix_length + 64);
    }
}

int64_t keel_blob_fs_next_dir(int64_t handle, uint8_t *name) {
    DIR *dir = (DIR *)(intptr_t)handle;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) return errno == 0 ? 0 : map_error(errno);
        const char *text = entry->d_name;
        if (strcmp(text, ".") == 0 || strcmp(text, "..") == 0 ||
            strncmp(text, ".keel-blob-", 11) == 0) continue;
        struct stat st;
        if (fstatat(dirfd(dir), text, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno == ENOENT) continue;
            return map_error(errno);
        }
        if (!S_ISDIR(st.st_mode)) continue;
        size_t length = strlen(text);
        if (length > 255) continue;
        memcpy(name, text, length);
        return (int64_t)length;
    }
}
