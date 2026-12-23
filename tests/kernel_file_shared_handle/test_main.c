/*
 * Two threads use one file handle, each at its own offset.
 *
 * NtReadFile and NtWriteFile with a ByteOffset work on that part of the file
 * whatever another thread does with the handle at the same time. The POSIX
 * backend used to seek and then read, so the other thread's seek could come
 * in between, and a loader thread got the data of the wrong place.
 *
 * Also checked: afterwards the position is behind the bytes that were read or
 * written, which a read without an offset goes on from.
 */
#include "kernel.h"

#include <stdio.h>
#include <string.h>

/* Provided by the generated title; nothing here calls a guest function. */
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);
recomp_func_t recomp_lookup(uint32_t xbox_va) { (void)xbox_va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);
recomp_func_t recomp_lookup_manual(uint32_t xbox_va) { (void)xbox_va; return NULL; }

enum { BLOCK = 512, BLOCKS = 64, ROUNDS = 40000 };

static HANDLE file;
static int failures;

static void check(int ok, const char *what)
{
    printf("  %-62s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

/* Block n is filled with the byte n. at < 0 means the current position. */
static int block_io(int writing, int n, int at)
{
    unsigned char buf[BLOCK];
    XBOX_IO_STATUS_BLOCK ios;
    LARGE_INTEGER off;
    NTSTATUS st;
    int i;

    off.QuadPart = (LONGLONG)at * BLOCK;
    memset(buf, writing ? n : 0xEE, sizeof buf);
    st = (writing ? xbox_NtWriteFile : xbox_NtReadFile)
         (file, NULL, NULL, NULL, &ios, buf, BLOCK, at < 0 ? NULL : &off);
    if (st != STATUS_SUCCESS || ios.Information != BLOCK)
        return 0;
    for (i = 0; i < BLOCK; i++)
        if (buf[i] != n)
            return 0;
    return 1;
}

/* Returns how many blocks were not the ones asked for. Each thread keeps to
 * its own half of the file, odd or even blocks. */
static DWORD WINAPI worker(LPVOID arg)
{
    int first = arg != NULL, i;
    DWORD bad = 0;

    for (i = 0; i < ROUNDS; i++) {
        int n = (i * 2 + first) % BLOCKS;
        bad += !block_io(i % 8 == 0, n, n);
    }
    return bad;
}

int main(void)
{
    HANDLE t[2];
    DWORD bad[2] = { 1, 1 };
    int i, ok = 1;

    file = CreateFileA("shared_handle.bin", GENERIC_READ | GENERIC_WRITE, 0,
                       NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    for (i = 0; i < BLOCKS; i++)
        ok &= block_io(1, i, i);
    check(ok, "write at an offset");

    check(block_io(0, 5, 5) && block_io(0, 6, -1),
          "a read without an offset goes on after a read with one");
    check(block_io(1, 9, 9) && block_io(0, 10, -1),
          "a read without an offset goes on after a write with one");

    for (i = 0; i < 2; i++)
        t[i] = CreateThread(NULL, 0, worker, (LPVOID)(ULONG_PTR)i, 0, NULL);
    for (i = 0; i < 2; i++) {
        WaitForSingleObject(t[i], INFINITE);
        GetExitCodeThread(t[i], &bad[i]);
        CloseHandle(t[i]);
    }
    if (bad[0] || bad[1])
        printf("  wrong blocks: %u and %u\n", (unsigned)bad[0], (unsigned)bad[1]);
    check(!bad[0] && !bad[1], "two threads each get their own blocks");

    ok = 1;
    for (i = 0; i < BLOCKS; i++)
        ok &= block_io(0, i, i);
    check(ok, "and nothing was written to the wrong place");

    xbox_NtClose(file);
    DeleteFileA("shared_handle.bin");
    printf("%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
