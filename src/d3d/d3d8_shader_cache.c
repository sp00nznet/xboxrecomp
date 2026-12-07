/* Opt-in persistent DXBC. Independently written for the current renderer.
 * SHA-256 identifies the compile inputs and binds the cached payload to them.
 * Only successful compiles are published, with a same-directory atomic rename.
 */
#define COBJMACROS
#include "d3d8_shader_cache.h"
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <bcrypt.h>

#define CACHE_LIMIT (16u << 20)
/* Each file holds a digest of (compile key, DXBC) followed by the DXBC.
 * The key digest itself names the file. No HLSL source is persisted. */
#define DIGEST_SIZE 32
static BCRYPT_ALG_HANDLE sha256;
static int initialized, enabled, stats;
static wchar_t folder[2048];
static unsigned char compiler_identity[DIGEST_SIZE];
static unsigned calls, hits, compiles, bad, writes;
static double compile_ms, compile_cpu_ms, io_ms;
static LARGE_INTEGER frequency;
static volatile LONG serial;
static INIT_ONCE cache_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION cache_lock;

static BOOL CALLBACK initialize_lock(PINIT_ONCE once, PVOID param, PVOID *context)
{
    (void)once; (void)param; (void)context;
    InitializeCriticalSection(&cache_lock);
    return TRUE;
}

static int digest(const void *first, ULONG first_size, const void *second,
                  ULONG second_size, unsigned char out[DIGEST_SIZE])
{
    BCRYPT_HASH_HANDLE hash;
    if (BCryptCreateHash(sha256, &hash, NULL, 0, NULL, 0, 0) < 0) return 0;
    int ok = BCryptHashData(hash, (PUCHAR)first, first_size, 0) >= 0 &&
        (!second_size || BCryptHashData(hash, (PUCHAR)second, second_size, 0) >= 0) &&
        BCryptFinishHash(hash, out, DIGEST_SIZE, 0) >= 0;
    BCryptDestroyHash(hash);
    return ok;
}

static double ticks_ms(LARGE_INTEGER a, LARGE_INTEGER b)
{ return (double)(b.QuadPart - a.QuadPart) * 1000.0 / (double)frequency.QuadPart; }

static uint64_t thread_time(void)
{
    FILETIME c, e, k, u;
    if (!GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u)) return 0;
    return (((uint64_t)k.dwHighDateTime << 32) | k.dwLowDateTime) +
           (((uint64_t)u.dwHighDateTime << 32) | u.dwLowDateTime);
}

static int utf8_path(const char *p, wchar_t *out, int count)
{ return p && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, p, -1, out, count) > 0; }

static int make_folder(wchar_t *path)
{
    wchar_t absolute[2048];
    size_t i, start = 3, n;
    DWORD length = GetFullPathNameW(path, 2048, absolute, NULL);
    if (!length || length >= 2048) return 0;
    wcscpy(path, absolute);
    n = wcslen(path);
    if (path[0] == L'\\' && path[1] == L'\\') {
        const wchar_t *server = wcschr(path + 2, L'\\');
        const wchar_t *share = server ? wcschr(server + 1, L'\\') : NULL;
        if (!server) return 0;
        start = share ? (size_t)(share - path) + 1 : n;
    }
    for (i = start; i <= n; i++) {
        if (path[i] == L'/' || path[i] == L'\\' || !path[i]) {
            wchar_t old = path[i];
            DWORD attr;
            path[i] = 0;
            if (!CreateDirectoryW(path, NULL) && GetLastError() != ERROR_ALREADY_EXISTS)
                fprintf(stderr, "[DXBC] mkdir failed %ls error %lu\n", path, GetLastError());
            attr = GetFileAttributesW(path);
            if (attr == INVALID_FILE_ATTRIBUTES) fprintf(stderr, "[DXBC] failed directory prefix: %ls\n", path);
            path[i] = old;
            if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) return 0;
        }
    }
    return 1;
}

static void initialize(void)
{
    const char *flag = getenv("RECOMP_D3D11_SHADER_CACHE");
    const char *dir = getenv("RECOMP_D3D11_SHADER_CACHE_DIR");
    BCRYPT_HASH_HANDLE hash;
    HMODULE dll = NULL;
    HMODULE imported_compiler;
    FARPROC compiler;
    wchar_t dll_path[2048];
    FILE *file;
    unsigned char block[65536];
    size_t n;
    if (initialized) return;
    initialized = 1;
    stats = getenv("RECOMP_D3D11_SHADER_CACHE_STATS") && *getenv("RECOMP_D3D11_SHADER_CACHE_STATS") == '1';
    QueryPerformanceFrequency(&frequency);
    if (!flag || *flag != '1') return;
    if (!dir || !*dir) return;
    if (!utf8_path(dir, folder, (int)(sizeof folder / sizeof folder[0])) || !make_folder(folder)) {
        if (stats) fprintf(stderr, "[DXBC] cache directory unavailable: %s (%lu)\n", dir, GetLastError());
        return;
    }
    /* A linked function address can be an import thunk in the executable.
     * Resolve the export first so identity follows the actual compiler image. */
    imported_compiler = GetModuleHandleW(D3DCOMPILER_DLL_W);
    compiler = imported_compiler ? GetProcAddress(imported_compiler, "D3DCompile") : NULL;
    if (!compiler || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        (LPCWSTR)(uintptr_t)compiler, &dll)) {
        if (stats) fprintf(stderr, "[DXBC] compiler module unavailable (%lu)\n", GetLastError());
        return;
    }
    n = GetModuleFileNameW(dll, dll_path, (DWORD)(sizeof dll_path / sizeof dll_path[0]));
    if (!n || n >= sizeof dll_path / sizeof dll_path[0]) return;
    file = _wfopen(dll_path, L"rb");
    if (!file) {
        if (stats) fprintf(stderr, "[DXBC] compiler image unreadable: %ls\n", dll_path);
        return;
    }
    if (BCryptOpenAlgorithmProvider(&sha256, BCRYPT_SHA256_ALGORITHM, NULL, 0) >= 0 &&
        BCryptCreateHash(sha256, &hash, NULL, 0, NULL, 0, 0) >= 0) {
        while ((n = fread(block, 1, sizeof block, file)) != 0)
            if (BCryptHashData(hash, block, (ULONG)n, 0) < 0) break;
        enabled = !n && !ferror(file) &&
            BCryptFinishHash(hash, compiler_identity, DIGEST_SIZE, 0) >= 0;
        BCryptDestroyHash(hash);
    }
    fclose(file);
}

static unsigned char *compile_key(const void *source, size_t length, const char *name,
    const char *entry, const char *profile, UINT f1, UINT f2, size_t *bytes)
{
    uint32_t fields[6];
    unsigned char *key, *at;
    size_t ns = name ? strlen(name) + 1 : 0, es = entry ? strlen(entry) + 1 : 0;
    size_t ps = profile ? strlen(profile) + 1 : 0;
    if (length > CACHE_LIMIT || ns > 4096 || es > 4096 || ps > 4096) return NULL;
    fields[0] = f1; fields[1] = f2; fields[2] = (uint32_t)ns;
    fields[3] = (uint32_t)es; fields[4] = (uint32_t)ps; fields[5] = (uint32_t)length;
    *bytes = sizeof compiler_identity + sizeof fields + ns + es + ps + length;
    key = (unsigned char *)malloc(*bytes);
    if (!key) return NULL;
    at = key;
#define APPEND(p, n) do { if (n) memcpy(at, p, n); at += (n); } while (0)
    APPEND(&compiler_identity, sizeof compiler_identity);
    APPEND(fields, sizeof fields);
    APPEND(name, ns); APPEND(entry, es); APPEND(profile, ps); APPEND(source, length);
#undef APPEND
    return key;
}

static int valid_dxbc(const void *data, size_t bytes)
{
    const unsigned char *p = (const unsigned char *)data;
    uint32_t version, length, chunks, i, offset, size;
    if (bytes < 36 || memcmp(p, "DXBC", 4)) return 0;
    memcpy(&version, p + 20, 4); memcpy(&length, p + 24, 4); memcpy(&chunks, p + 28, 4);
    if (version != 1 || length != bytes || !chunks || chunks > (bytes - 32) / 4) return 0;
    for (i = 0; i < chunks; i++) {
        memcpy(&offset, p + 32 + i * 4, 4);
        if (offset < 32 + chunks * 4 || offset > bytes - 8) return 0;
        memcpy(&size, p + offset + 4, 4);
        if (size > bytes - offset - 8) return 0;
    }
    return 1;
}

static int load_blob(const wchar_t *path, const unsigned char id[DIGEST_SIZE], ID3DBlob **code)
{
    unsigned char stored[DIGEST_SIZE], actual[DIGEST_SIZE];
    long total;
    FILE *file = _wfopen(path, L"rb");
    if (!file) return 0;
    int ok = 0;
    if (!fseek(file, 0, SEEK_END) && (total = ftell(file)) > DIGEST_SIZE &&
        total <= CACHE_LIMIT + DIGEST_SIZE && !fseek(file, 0, SEEK_SET)) {
        ULONG size = (ULONG)total - DIGEST_SIZE;
        ID3DBlob *blob = NULL;
        if (fread(stored, 1, DIGEST_SIZE, file) == DIGEST_SIZE &&
            SUCCEEDED(D3DCreateBlob(size, &blob))) {
            void *bytes = ID3D10Blob_GetBufferPointer(blob);
            ok = fread(bytes, 1, size, file) == size && valid_dxbc(bytes, size) &&
                digest(id, DIGEST_SIZE, bytes, size, actual) &&
                !memcmp(stored, actual, DIGEST_SIZE);
            if (ok) *code = blob;
            else ID3D10Blob_Release(blob);
        }
    }
    fclose(file);
    if (!ok) bad++;
    return ok;
}

static void store_blob(const wchar_t *path, const unsigned char id[DIGEST_SIZE], ID3DBlob *code)
{
    wchar_t temp[2304];
    unsigned char checksum[DIGEST_SIZE];
    size_t size = ID3D10Blob_GetBufferSize(code);
    const void *bytes = ID3D10Blob_GetBufferPointer(code);
    if (size > CACHE_LIMIT || !valid_dxbc(bytes, size) ||
        !digest(id, DIGEST_SIZE, bytes, (ULONG)size, checksum)) return;
    if (_snwprintf(temp, sizeof temp / sizeof temp[0], L"%ls.%lu.%lu.%ld.tmp", path,
        GetCurrentProcessId(), GetCurrentThreadId(), InterlockedIncrement(&serial)) < 0) return;
    FILE *file = _wfopen(temp, L"wb");
    if (!file) return;
    int ok = fwrite(checksum, 1, DIGEST_SIZE, file) == DIGEST_SIZE &&
        fwrite(bytes, 1, size, file) == size;
    if (fclose(file) == 0 && ok && MoveFileExW(temp, path, MOVEFILE_REPLACE_EXISTING)) writes++;
    else DeleteFileW(temp);
}

void d3d8_shader_cache_stats(D3D8ShaderCacheStats *out)
{
    if (!out) return;
    InitOnceExecuteOnce(&cache_once, initialize_lock, NULL, NULL);
    EnterCriticalSection(&cache_lock);
    out->calls = calls; out->hits = hits; out->compiles = compiles;
    out->bad = bad; out->writes = writes;
    LeaveCriticalSection(&cache_lock);
}

HRESULT d3d8_compile_cached(LPCVOID source, SIZE_T length, LPCSTR name,
    const D3D_SHADER_MACRO *defines, ID3DInclude *include, LPCSTR entry,
    LPCSTR profile, UINT f1, UINT f2, ID3DBlob **code, ID3DBlob **errors)
{
    unsigned char *key = NULL;
    size_t key_bytes = 0;
    unsigned char identity[DIGEST_SIZE];
    uint64_t cpu = 0;
    LARGE_INTEGER a = {0}, b = {0};
    wchar_t path[2200];
    HRESULT hr = S_OK;
    ID3DBlob *local_messages = NULL;
    const char *cache_flag = getenv("RECOMP_D3D11_SHADER_CACHE");
    const char *stats_flag = getenv("RECOMP_D3D11_SHADER_CACHE_STATS");
    if ((!cache_flag || *cache_flag != '1') && (!stats_flag || *stats_flag != '1'))
        return D3DCompile(source, length, name, defines, include, entry, profile, f1, f2, code, errors);
    InitOnceExecuteOnce(&cache_once, initialize_lock, NULL, NULL);
    EnterCriticalSection(&cache_lock);
    initialize();
    calls++;
    if (code) *code = NULL;
    if (errors) *errors = NULL;
    if (enabled && source && code && !defines && !include && !(f1 & D3DCOMPILE_DEBUG))
        key = compile_key(source, length, name, entry, profile, f1, f2, &key_bytes);
    if (key && !digest(key, (ULONG)key_bytes, NULL, 0, identity)) {
        free(key);
        key = NULL;
    }
    if (key) {
        static const wchar_t hex[] = L"0123456789abcdef";
        wchar_t filename[DIGEST_SIZE * 2 + 1];
        for (size_t i = 0; i < DIGEST_SIZE; i++) {
            filename[2 * i] = hex[identity[i] >> 4];
            filename[2 * i + 1] = hex[identity[i] & 15];
        }
        filename[DIGEST_SIZE * 2] = 0;
        _snwprintf(path, sizeof path / sizeof path[0], L"%ls/%ls.dxbc", folder, filename);
        if (stats) QueryPerformanceCounter(&a);
        if (load_blob(path, identity, code)) {
            hits++;
            if (stats) { QueryPerformanceCounter(&b); io_ms += ticks_ms(a, b); }
            goto done;
        }
        if (stats) { QueryPerformanceCounter(&b); io_ms += ticks_ms(a, b); }
    }
    if (stats) { QueryPerformanceCounter(&a); cpu = thread_time(); }
    compiles++;
    hr = D3DCompile(source, length, name, defines, include, entry, profile, f1, f2, code,
                    key && !errors ? &local_messages : errors);
    if (stats) {
        QueryPerformanceCounter(&b); compile_ms += ticks_ms(a, b);
        compile_cpu_ms += (double)(thread_time() - cpu) / 10000.0;
    }
    if (SUCCEEDED(hr) && key && code && *code && !local_messages && !(errors && *errors)) {
        if (stats) QueryPerformanceCounter(&a);
        store_blob(path, identity, *code);
        if (stats) { QueryPerformanceCounter(&b); io_ms += ticks_ms(a, b); }
    }
done:
    if (local_messages) ID3D10Blob_Release(local_messages);
    free(key);
    if (stats) fprintf(stderr, "[DXBC] enabled=%d calls=%u hits=%u compiles=%u compile_ms=%.3f compile_cpu_ms=%.3f io_ms=%.3f bad=%u writes=%u\n",
        enabled, calls, hits, compiles, compile_ms, compile_cpu_ms, io_ms, bad, writes);
    LeaveCriticalSection(&cache_lock);
    return hr;
}
