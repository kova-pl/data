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

static char last_module_path[MAX_PATH];
static char staged_runtime[MAX_PATH];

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
    return GetProcAddress(module, name);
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
