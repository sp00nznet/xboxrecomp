/* The periodic [GPU] report is one write, and no other line waits for it.
 *
 * nv2a_pb_exec.c is included, so that its fwrite calls can be counted. stderr
 * goes to a file (argv[1]): a print that went around the report's buffer
 * would show there. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int s_writes;
static size_t s_wrote;
static size_t counted_fwrite(const void *p, size_t size, size_t n, FILE *f)
{
    if (f == stderr) {
        s_writes++;
        s_wrote += size * n;
    }
    return fwrite(p, size, n, f);
}
#define fwrite counted_fwrite
#include "../../src/kernel/nv2a_pb_exec.c"
#undef fwrite

/* ---- what the executor expects the runtime to provide ------------------ */
static uint8_t s_mem[0x10000];
ptrdiff_t xbox_GetMemoryOffset(void) { return (ptrdiff_t)s_mem; }
uint32_t g_xbox_image_lo, g_xbox_image_hi;
uint32_t g_xbox_stack_base, g_xbox_stack_size;
uint32_t xbox_ContiguousAllocatedBytes(void) { return 0; }
void xbox_FramebufferWindowSet(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_FramebufferWindowSetAA(uint32_t sy) { (void)sy; }
uint32_t xbox_Nv2aFenceWordVa(void) { return 0; }
/* Hooks an executor may or may not call; without a call they are unused. */
uint32_t xbox_D3dSemaphoreVa(void) { return 0; }
int xbox_D3dCaughtUpFillEnabled(void) { return 0; }
void xbox_Nv2aProgressNotify(void) {}
int nv2a_pb_dma_walk(void) { return 1; }
void xbox_FramebufferWindowStart(void) {}
void xbox_FramebufferWindowFrameStats(uint32_t draws) { (void)draws; }
void xbox_FramebufferWindowPresent(uint32_t va, uint32_t pitch) { (void)va; (void)pitch; }
void xbox_Nv2aFrameCounterFlip(void) {}
int nv2a_pb_scan_in_call(void) { return 0; }
uint32_t xbox_VblankCount(void) { return 0; }
uint64_t xbox_HostNowNs(void) { return 1; }
uint32_t xbox_Nv2aFrameCountersOwned(void) { return 0; }
int xbox_Nv2aPgraphRaise(uint32_t addr, uint32_t data) { (void)addr; (void)data; return 0; }
int xbox_Nv2aPgraphWaitAck(uint32_t timeout_ms) { (void)timeout_ms; return 1; }
volatile uint32_t *xbox_Nv2aRegPtr(uint32_t offset) { (void)offset; return NULL; }

static int s_fail;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); s_fail = 1; } } while (0)

/* The text the log got since the last call. */
static const char *s_path;
static const char *new_text(void)
{
    static char text[1 << 17];
    static long at;
    size_t n = 0;
    FILE *f = fopen(s_path, "rb");

    if (f) {
        fseek(f, at, SEEK_SET);
        n = fread(text, 1, sizeof text - 1, f);
        at += (long)n;
        fclose(f);
    }
    text[n] = 0;
    return text;
}

#if defined(_WIN32)
static DWORD WINAPI other_thread(void *p) { (void)p; fprintf(stderr, "other\n"); return 0; }
static void print_from_other_thread(void)
{
    HANDLE t = CreateThread(NULL, 0, other_thread, NULL, 0, NULL);
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
}
#else
static void *other_thread(void *p) { (void)p; fprintf(stderr, "other\n"); return NULL; }
static void print_from_other_thread(void)
{
    pthread_t t;
    pthread_create(&t, NULL, other_thread, NULL);
    pthread_join(t, NULL);
}
#endif

int main(int argc, char **argv)
{
    static char big[2 * sizeof s_report];
    const char *a, *b;
    int i;

    s_path = argc > 1 ? argv[1] : "nv2a-log-writes.log";
    if (!freopen(s_path, "wb", stderr)) {
        printf("cannot write %s\n", s_path);
        return 2;
    }
    setvbuf(stderr, NULL, _IONBF, 0);        /* as a title's stderr is */

    /* 400 draws: counted, and not a line about them. */
    for (i = 0; i < 400; i++) {
        nv2a_pb_exec_method(0, 0x17FC, 5);           /* BEGIN_END: triangles */
        nv2a_pb_exec_method(0, 0x1800, 0);           /* two indices */
        nv2a_pb_exec_method(0, 0x17FC, 0);
    }
    CHECK(s_gpu.draws == 400);
    CHECK(!strstr(new_text(), "draw #"));

    /* The report is one write, its lines whole and in order. */
    s_gpu.blend_npairs = 1;
    s_gpu.blend_pairs[0] = 0x00050006;
    nv2a_pb_exec_method(0, 0x1FF0, 0x3F800000);      /* one nobody decodes */
    nv2a_pb_exec_report();
    a = new_text();
    CHECK(s_writes == 1 && s_wrote == strlen(a));
    a = strstr(a, "[GPU] draws 400 ");
    b = a ? strstr(a, "[GPU]   blend pairs (src/dst): 5/6\n[GPU]   program attribute") : NULL;
    CHECK(b && strstr(b, "0x1FF0 x1        last=0x3F800000 (1.0000)\n"));

    /* A line of its own is in the log at once. */
    fprintf(stderr, "one line\n");
    CHECK(!strcmp(new_text(), "one line\n"));

    /* So is another thread's, while a report is being put together. */
    report_begin();
    fprintf(stderr, "in the ");
    print_from_other_thread();
    CHECK(!strcmp(new_text(), "other\n"));
    fprintf(stderr, "report");
    fputc('\n', stderr);
    report_end();
    CHECK(!strcmp(new_text(), "in the report\n"));

    /* A report the buffer can't hold: nothing is lost, and the order stays. */
    memset(big, 'x', sizeof big - 1);
    report_begin();
    for (i = 0; i < 5000; i++)
        fprintf(stderr, "line %d\n", i);
    fprintf(stderr, "%s\n", big);
    report_end();
    a = new_text();
    for (i = 0; i < 5000 && a; i++) {
        char want[32];
        int k = snprintf(want, sizeof want, "line %d\n", i);
        a = strncmp(a, want, (size_t)k) ? NULL : a + k;
    }
    CHECK(a && !strncmp(a, big, sizeof big - 1) && !strcmp(a + sizeof big - 1, "\n"));

    printf(s_fail ? "nv2a_log_writes FAILED\n" : "nv2a_log_writes OK\n");
    return s_fail;
}
