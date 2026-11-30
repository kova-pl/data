/*
 * Test-only compatibility layer for the fixed Unix codec names in
 * x.kafka.compress. The Windows workflow stages this DLL beside the runtime
 * libraries and supplies DWU031_RUNTIME as an absolute job-private directory.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

static char last_module_path[MAX_PATH];
static char staged_runtime[MAX_PATH];

/* Kafka's ZStream uses 64-bit usize fields where Windows zlib uses 32-bit
 * unsigned long. Keep a native stream at a stable address: zlib retains a
 * back-pointer to it between init, step and end calls. */
typedef struct {
    Bytef *next_in;
    uint32_t avail_in;
    uint64_t total_in;
    Bytef *next_out;
    uint32_t avail_out;
    uint64_t total_out;
    char *msg;
    void *state;
    alloc_func alloc;
    free_func release;
    voidpf opaque;
    int32_t data_type;
    uint64_t adler;
    uint64_t reserved;
} KeelZStream;

_Static_assert(sizeof(KeelZStream) == 112, "Kafka x64 ZStream layout");
_Static_assert(sizeof(z_stream) == 88, "Windows x64 z_stream layout");

typedef int (ZEXPORT *ZStep)(z_streamp, int);
typedef int (ZEXPORT *ZEnd)(z_streamp);
typedef int (ZEXPORT *ZDeflateInit)(z_streamp, int, int, int, int, int, const char *, int);
typedef int (ZEXPORT *ZInflateInit)(z_streamp, int, const char *, int);

typedef struct {
    z_stream native;
    ZStep step;
    ZEnd end;
} ZAdapter;

static void zlib_result(KeelZStream *stream, const z_stream *native) {
    stream->next_in = native->next_in;
    stream->avail_in = native->avail_in;
    stream->total_in = native->total_in;
    stream->next_out = native->next_out;
    stream->avail_out = native->avail_out;
    stream->total_out = native->total_out;
    stream->msg = native->msg;
    stream->alloc = native->zalloc;
    stream->release = native->zfree;
    stream->opaque = native->opaque;
    stream->data_type = native->data_type;
    stream->adler = native->adler;
    stream->reserved = native->reserved;
}

static int zlib_init(KeelZStream *stream, int level, int method, int window_bits,
                     int mem_level, int strategy, const char *version, int size, int read) {
    if (size != (int)sizeof(*stream)) return Z_VERSION_ERROR;
    if (stream == NULL) return Z_STREAM_ERROR;
    HMODULE module = GetModuleHandleA("zlib1.dll");
    FARPROC init = GetProcAddress(module, read ? "inflateInit2_" : "deflateInit2_");
    FARPROC step = GetProcAddress(module, read ? "inflate" : "deflate");
    FARPROC end = GetProcAddress(module, read ? "inflateEnd" : "deflateEnd");
    if (init == NULL || step == NULL || end == NULL) return Z_STREAM_ERROR;

    ZAdapter *adapter = calloc(1, sizeof(*adapter));
    if (adapter == NULL) return Z_MEM_ERROR;
    adapter->step = (ZStep)step;
    adapter->end = (ZEnd)end;
    adapter->native.next_in = stream->next_in;
    adapter->native.avail_in = stream->avail_in;
    adapter->native.next_out = stream->next_out;
    adapter->native.avail_out = stream->avail_out;
    adapter->native.zalloc = stream->alloc;
    adapter->native.zfree = stream->release;
    adapter->native.opaque = stream->opaque;
    int status = read
        ? ((ZInflateInit)init)(&adapter->native, window_bits, version, (int)sizeof(z_stream))
        : ((ZDeflateInit)init)(&adapter->native, level, method, window_bits, mem_level,
                              strategy, version, (int)sizeof(z_stream));
    zlib_result(stream, &adapter->native);
    if (status != Z_OK) {
        free(adapter);
        stream->state = NULL;
    } else {
        stream->state = adapter;
    }
    return status;
}

static int keel_deflate_init(KeelZStream *stream, int level, int method, int window_bits,
                             int mem_level, int strategy, const char *version, int size) {
    return zlib_init(stream, level, method, window_bits, mem_level, strategy, version, size, 0);
}

static int keel_inflate_init(KeelZStream *stream, int window_bits, const char *version, int size) {
    return zlib_init(stream, 0, 0, window_bits, 0, 0, version, size, 1);
}

static int keel_zlib_step(KeelZStream *stream, int flush) {
    if (stream == NULL || stream->state == NULL) return Z_STREAM_ERROR;
    ZAdapter *adapter = stream->state;
    adapter->native.next_in = stream->next_in;
    adapter->native.avail_in = stream->avail_in;
    adapter->native.next_out = stream->next_out;
    adapter->native.avail_out = stream->avail_out;
    int status = adapter->step(&adapter->native, flush);
    zlib_result(stream, &adapter->native);
    return status;
}

static int keel_zlib_end(KeelZStream *stream) {
    if (stream == NULL || stream->state == NULL) return Z_STREAM_ERROR;
    ZAdapter *adapter = stream->state;
    int status = adapter->end(&adapter->native);
    zlib_result(stream, &adapter->native);
    free(adapter);
    stream->state = NULL;
    return status;
}

static const char *module_basename(const char *path) {
    const char *backslash = strrchr(path, '\\');
    const char *slash = strrchr(path, '/');
    if (slash != NULL && (backslash == NULL || slash > backslash)) backslash = slash;
    return backslash == NULL ? path : backslash + 1;
}

static int capture_runtime(void) {
    if (staged_runtime[0] != '\0') return 1;
    const char *runtime = getenv("DWU031_RUNTIME");
    if (runtime == NULL || runtime[0] == '\0' || strchr(runtime, '\\') == NULL || runtime[1] != ':') {
        SetLastError(ERROR_INVALID_PARAMETER);
        return 0;
    }
    size_t length = strlen(runtime);
    while (length > 3 && (runtime[length - 1] == '\\' || runtime[length - 1] == '/')) length--;
    if (length >= sizeof(staged_runtime)) {
        SetLastError(ERROR_BUFFER_OVERFLOW);
        return 0;
    }
    memcpy(staged_runtime, runtime, length);
    staged_runtime[length] = '\0';
    return 1;
}

/* LoadLibraryExA with an explicit DLL directory and System32 search avoids
 * PATH and the current working directory. A test process can therefore never
 * silently load a codec from the checkout or build tree. Resolve only after
 * checking that the module came from the expected directory. */
static HMODULE load_staged(const char *path, const char *filename) {
    HMODULE module = LoadLibraryExA(
        path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (module == NULL) return NULL;

    char actual[MAX_PATH];
    DWORD length = GetModuleFileNameA(module, actual, sizeof(actual));
    if (length == 0 || length >= sizeof(actual)) {
        FreeLibrary(module);
        SetLastError(ERROR_INVALID_DLL);
        return NULL;
    }
    char expected[MAX_PATH];
    const int expected_length = snprintf(expected, sizeof(expected), "%s\\%s", staged_runtime, filename);
    if (expected_length < 0 || (size_t)expected_length >= sizeof(expected) ||
        length != (DWORD)expected_length || _stricmp(actual, expected) != 0) {
        FreeLibrary(module);
        SetLastError(ERROR_INVALID_DLL);
        return NULL;
    }
    return module;
}

static const char *codec_filename(const char *name) {
    if (strcmp(name, "libz.so.1") == 0 || strcmp(name, "libz.dylib") == 0 ||
        strcmp(name, "/usr/lib/libz.1.dylib") == 0) {
        return "zlib1.dll";
    }
    if (strcmp(name, "liblz4.so.1") == 0 || strcmp(name, "liblz4.dylib") == 0 ||
        strcmp(name, "/opt/homebrew/lib/liblz4.dylib") == 0) {
        return "lz4.dll";
    }
    if (strcmp(name, "libzstd.so.1") == 0 || strcmp(name, "libzstd.dylib") == 0 ||
        strcmp(name, "/opt/homebrew/lib/libzstd.dylib") == 0) {
        return "zstd.dll";
    }
    return NULL;
}

__declspec(dllexport) HMODULE dlopen(const char *name, int mode) {
    (void)mode;
    const char *filename = codec_filename(name);
    if (filename == NULL || !capture_runtime()) {
        SetLastError(ERROR_INVALID_PARAMETER);
        return NULL;
    }

    char path[MAX_PATH];
    const int length = snprintf(path, sizeof(path), "%s\\%s", staged_runtime, filename);
    if (length < 0 || (size_t)length >= sizeof(path)) {
        SetLastError(ERROR_BUFFER_OVERFLOW);
        return NULL;
    }
    HMODULE module = load_staged(path, filename);
    if (module == NULL) return NULL;

    DWORD evidence_length = GetModuleFileNameA(module, last_module_path, sizeof(last_module_path));
    if (evidence_length == 0 || evidence_length >= sizeof(last_module_path) ||
        _stricmp(module_basename(last_module_path), filename) != 0) {
        FreeLibrary(module);
        SetLastError(ERROR_INVALID_DLL);
        return NULL;
    }
    return module;
}

__declspec(dllexport) FARPROC dlsym(HMODULE module, const char *name) {
    FARPROC address = GetProcAddress(module, name);
    if (address == NULL || module != GetModuleHandleA("zlib1.dll")) return address;
    if (strcmp(name, "deflateInit2_") == 0) return (FARPROC)keel_deflate_init;
    if (strcmp(name, "inflateInit2_") == 0) return (FARPROC)keel_inflate_init;
    if (strcmp(name, "deflate") == 0 || strcmp(name, "inflate") == 0) return (FARPROC)keel_zlib_step;
    if (strcmp(name, "deflateEnd") == 0 || strcmp(name, "inflateEnd") == 0) return (FARPROC)keel_zlib_end;
    return address;
}

__declspec(dllexport) int dlclose(HMODULE module) {
    return FreeLibrary(module) ? 0 : -1;
}

__declspec(dllexport) const char *dwu031_last_module_path(void) {
    return last_module_path;
}

__declspec(dllexport) int dwu031_is_staged_module(const char *filename) {
    if (filename == NULL || filename[0] == '\0' || strpbrk(filename, "\\/:") != NULL ||
        !capture_runtime()) return 0;

    char path[MAX_PATH];
    const int length = snprintf(path, sizeof(path), "%s\\%s", staged_runtime, filename);
    if (length < 0 || (size_t)length >= sizeof(path)) return 0;
    HMODULE module = GetModuleHandleA(filename);
    if (module == NULL) return 0;

    char actual[MAX_PATH];
    DWORD actual_length = GetModuleFileNameA(module, actual, (DWORD)sizeof(actual));
    return actual_length != 0 && actual_length < (DWORD)sizeof(actual) &&
           actual_length == (DWORD)strlen(path) && _stricmp(actual, path) == 0;
}
