/*
 * RECOMP_D3D_DEVICE: XDK D3D waits until the word at *(device+0x30) catches
 * up with its write sequence at device+0x2C. Given the guest global holding
 * the device pointer, the runtime has to answer that wait:
 *
 *   without RECOMP_PB_EXEC   the fence mirror copies +0x2C into the word
 *   with RECOMP_PB_EXEC      the executor's semaphore releases land there
 *
 * The device is built after start, so both must follow the pointer chain
 * when it appears, not when the switch is read. A GPU word lives in
 * contiguous memory; a chain that ends anywhere else (a wrong guess at the
 * global) must not be written. Addresses are made up.
 */
#include "xbox_memory_layout.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(unsigned int va) { (void)va; return 0; }
recomp_func_t recomp_lookup_manual(unsigned int va) { (void)va; return 0; }

#define DEV_PTR 0x00300000u   /* the title's global */
#define DEV     0x00301000u   /* the device D3D builds */
#define SEM     0x80200000u   /* the word only the GPU moves (contiguous) */
#define RAM     0x00302000u   /* ordinary title data */

static int failures;
static void check(int ok, const char *what)
{
    printf("  %-52s %s\n", what, ok ? "PASS" : "FAIL");
    if (!ok) failures++;
}

static volatile uint32_t *guest(uint32_t va)
{
    return (volatile uint32_t *)((uintptr_t)va + xbox_GetMemoryOffset());
}

static unsigned char *load(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    unsigned char *buf;
    long len;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    rewind(f);
    buf = malloc((size_t)len);
    *n = fread(buf, 1, (size_t)len, f);
    fclose(f);
    return buf;
}

static void build_device(void)
{
    *guest(DEV_PTR) = DEV;
    *guest(DEV + 0x2C) = 1234;
    *guest(DEV + 0x30) = SEM;
    *guest(SEM) = 7;
}

int main(int argc, char **argv)
{
    size_t n = 0;
    unsigned char *xbe = load(argc > 1 ? argv[1] : "tools/conformance/test.xbe", &n);
    int i;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (!xbe) {
        fprintf(stderr, "no XBE -- run: python3 tools/conformance/mkxbe.py\n");
        return 2;
    }

    /* Caught up: no executor, so the mirror stands in for the GPU. */
    setenv("RECOMP_D3D_DEVICE", "0x00300000", 1);
    unsetenv("RECOMP_PB_EXEC");
    if (!xbox_MemoryLayoutInit(xbe, n)) {
        printf("memory layout did not come up\n");
        return 1;
    }
    check(xbox_D3dSemaphoreVa() == 0, "mirror mode: executor is not handed the word");
    build_device();
    for (i = 0; i < 200 && *guest(SEM) != 1234; i++)
        usleep(5000);
    check(*guest(SEM) == 1234, "mirror copies the write sequence into the word");
    *guest(DEV + 0x2C) = 1240;
    for (i = 0; i < 200 && *guest(SEM) != 1240; i++)
        usleep(5000);
    check(*guest(SEM) == 1240, "and keeps up as D3D writes more");
    *guest(DEV + 0x30) = RAM;          /* not a GPU word: a wrong global */
    *guest(RAM) = 7;
    usleep(50000);
    check(*guest(RAM) == 7, "mirror leaves title data alone");
    /* A project's own mirror keeps writing where it was told. */
    *guest(DEV_PTR + 0x100) = DEV + 0x200;
    *guest(DEV + 0x200 + 0x2C) = 55;
    *guest(DEV + 0x200 + 0x30) = RAM + 0x10;
    xbox_Nv2aMirrorFence(DEV_PTR + 0x100, 0x2C, 0x30);
    for (i = 0; i < 200 && *guest(RAM + 0x10) != 55; i++)
        usleep(5000);
    check(*guest(RAM + 0x10) == 55, "a project's mirror still writes RAM");
    xbox_MemoryLayoutShutdown();

    /* Honest: the executor owns the word. */
    setenv("RECOMP_PB_EXEC", "1", 1);
    if (!xbox_MemoryLayoutInit(xbe, n)) {
        printf("memory layout did not come up twice\n");
        return 1;
    }
    *guest(DEV_PTR) = 0;
    check(xbox_D3dSemaphoreVa() == 0, "executor mode: 0 before the device exists");
    build_device();
    check(xbox_D3dSemaphoreVa() == SEM, "executor mode: the word D3D reads");
    *guest(DEV + 0x30) = SEM + 0x40;   /* device reset moves it */
    check(xbox_D3dSemaphoreVa() == SEM + 0x40, "follows the field after a reset");
    *guest(DEV + 0x30) = SEM + 2;
    check(xbox_D3dSemaphoreVa() == 0, "rejects an unaligned word");
    *guest(DEV + 0x30) = RAM;
    check(xbox_D3dSemaphoreVa() == 0, "rejects a word outside contiguous memory");
    setenv("RECOMP_D3D_CAUGHT_UP", "1", 1);
    xbox_MemoryLayoutShutdown();
    xbox_MemoryLayoutInit(xbe, n);
    build_device();
    check(xbox_D3dSemaphoreVa() == 0, "RECOMP_D3D_CAUGHT_UP keeps the executor off it");
    xbox_MemoryLayoutShutdown();

    /* A title with its own D3D: the pair sits at other offsets. */
    unsetenv("RECOMP_D3D_CAUGHT_UP");
    setenv("RECOMP_D3D_DEVICE", "0x00300000:0x10:0x80", 1);
    xbox_MemoryLayoutInit(xbe, n);
    build_device();
    *guest(DEV + 0x80) = SEM + 0x20;
    check(xbox_D3dSemaphoreVa() == SEM + 0x20, "va:put:get reads the word at the given offset");
    xbox_MemoryLayoutShutdown();
    setenv("RECOMP_D3D_DEVICE", "0x00300000", 1);   /* plain form again */
    xbox_MemoryLayoutInit(xbe, n);
    build_device();
    check(xbox_D3dSemaphoreVa() == SEM, "the plain form goes back to +0x30");
    xbox_MemoryLayoutShutdown();

    printf("%s\n", failures ? "FAILED" : "all passed");
    free(xbe);
    return failures != 0;
}
