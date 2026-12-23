#include "kernel.h"
#include "xbox_memory_layout.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define setenv(k, v, o) _putenv_s(k, v)
#define unsetenv(k)     _putenv_s(k, "")   /* an empty value removes it */
#endif

typedef void (*guest_fn)(void);
extern guest_fn recomp_lookup_kernel(uint32_t);
extern RECOMP_TLS uint32_t g_eax, g_esp;
extern ptrdiff_t g_xbox_mem_offset;
void *recomp_lookup(ULONG a) { (void)a; abort(); }
void *recomp_lookup_manual(ULONG a) { (void)a; abort(); }

static uint8_t *mem;

/* NtDeviceIoControlFile (ordinal 196) on the synthetic DVD handle, with a
 * 44-byte SCSI_PASS_THROUGH_DIRECT for READ DVD STRUCTURE (0xAD) of `layer`/`format`
 * whose `len`-byte DataBuffer (and 16 bytes past it) starts out as 0xCC. 1 when the call
 * returned STATUS_SUCCESS with ScsiStatus GOOD. */
static int read_dvd_structure(uint32_t layer, uint32_t format, uint32_t len)
{
    uint32_t *sp;
    memset(mem + 0x30000, 0, 44);
    mem[0x30000 + 2] = 0x02;                            /* ScsiStatus: CHECK CONDITION */
    *(uint32_t *)(mem + 0x30000 + 12) = len;            /* DataTransferLength */
    *(uint32_t *)(mem + 0x30000 + 20) = 0x31000;        /* DataBuffer */
    mem[0x30000 + 28] = 0xAD;                           /* READ DVD STRUCTURE */
    mem[0x30000 + 28 + 6] = (uint8_t)layer;
    mem[0x30000 + 28 + 7] = (uint8_t)format;
    memset(mem + 0x31000, 0xCC, len + 16);              /* and past it: no overrun */

    sp = (uint32_t *)(mem + 0x20000);
    memset(sp, 0, 64);
    sp[0] = 0xBEEF0001;
    sp[1] = 0xDECD0001;                                 /* synthetic DVD handle */
    sp[5] = 0x32000;                                    /* IoStatusBlock */
    sp[6] = 0x4D014;                                    /* IOCTL_SCSI_PASS_THROUGH_DIRECT */
    sp[7] = 0x30000;                                    /* input */
    sp[8] = 44;
    g_esp = 0x20000;
    recomp_lookup_kernel(*(uint32_t *)(mem + 0x10000))();

    if (g_eax != 0 || g_esp != 0x2002C) { fprintf(stderr, "FAIL status=%08X esp=%08X\n", g_eax, g_esp); return 0; }
    if (mem[0x30000 + 2] != 0) { puts("FAIL ScsiStatus not GOOD"); return 0; }
    return 1;
}

int main(void)
{
    const uint8_t *d;
    uint32_t i;
    int ok = 1;
    mem = VirtualAlloc(NULL, 16 * 1024 * 1024, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!mem) return 10;
    d = mem + 0x31000;
    g_xbox_mem_offset = (ptrdiff_t)mem;
    *(uint32_t *)(mem + 0x10000) = 0x800000C4;          /* ordinal 196 */
    xbox_kernel_set_thunk_address(0x10000, 1);
    xbox_kernel_bridge_init();

    /* Default: GOOD, and the DataBuffer zeroed. */
    unsetenv("RECOMP_DVD_STRUCTURE");
    ok &= read_dvd_structure(0, 0x00, 64);
    for (i = 0; i < 64; i++)
        if (d[i]) { puts("FAIL DataBuffer not zeroed"); ok = 0; break; }

    setenv("RECOMP_DVD_STRUCTURE", "0", 1);                /* 0 is off too */
    ok &= read_dvd_structure(0, 0x00, 64);
    for (i = 0; i < 64; i++)
        if (d[i]) { puts("FAIL =0 is not off"); ok = 0; break; }

    /* RECOMP_DVD_STRUCTURE=1: a DVD-ROM drive's reply. */
    setenv("RECOMP_DVD_STRUCTURE", "1", 1);
    ok &= read_dvd_structure(0, 0x00, 2052);               /* physical format */
    if (d[0] != 0x08 || d[1] != 0x02 || d[4] != 1 || d[5] != 0x0F || d[6] != 1
        || d[8] | d[9] | d[10] | d[11]                  /* start sector 0 */
        || d[12] != 0x00 || d[13] != 0x3A || d[14] != 0x4D || d[15] != 0x4F
        || memcmp(d + 12, d + 16, 4)                    /* layer 0 ends there too */
        || d[2051] != 0) { puts("FAIL physical format reply"); ok = 0; }
    ok &= read_dvd_structure(0, 0x01, 8);                  /* copyright: none */
    if (d[0] != 0 || d[1] != 6 || d[4] || d[5]) { puts("FAIL copyright reply"); ok = 0; }
    ok &= read_dvd_structure(0, 0x00, 4);                  /* short buffer: no overrun */
    if (d[0] != 0x08 || d[1] != 0x02 || d[4] != 0xCC) { puts("FAIL short buffer"); ok = 0; }
    ok &= read_dvd_structure(0, 0x30, 16);                 /* unknown format: zeros */
    for (i = 0; i < 16; i++)
        if (d[i]) { puts("FAIL unknown format not zeroed"); ok = 0; break; }

    /* The Xbox security-sector read: TimeDate from the XBE certificate at
     * +0x4AB, SHA-1(uint32 0x4CB, bytes 4..0x4CF) at +0x4CF. */
    {
        static const uint8_t want[20] = {
            0x06, 0x21, 0xB5, 0xB8, 0x00, 0x00, 0xA0, 0xA6, 0x41, 0x3C,
            0x46, 0x99, 0x0D, 0x17, 0xE7, 0x82, 0x21, 0x5D, 0x04, 0x2C };
        *(uint32_t *)(mem + 0x10118) = 0x11000;         /* certificate */
        *(uint32_t *)(mem + 0x11004) = 0x12345678;      /* its TimeDate */
        ok &= read_dvd_structure(0xFE, 0x00, 0x664);
        if (*(const uint32_t *)(d + 0x4AB) != 0x12345678 || memcmp(d + 0x4CF, want, 20)
            || d[0x4E3] != 0 || d[0x663] != 0 || d[0x664] != 0xCC) {
            puts("FAIL security sector reply"); ok = 0;
        }
    }
    unsetenv("RECOMP_DVD_STRUCTURE");

    VirtualFree(mem, 0, MEM_RELEASE);
    if (!ok) return 1;
    puts("PASS: DVD READ DVD STRUCTURE: zeroed by default, a drive's reply (and the Xbox security sector) with RECOMP_DVD_STRUCTURE");
    return 0;
}
