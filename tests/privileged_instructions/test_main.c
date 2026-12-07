/* Real lifted instructions linked against main's runtime. No title assets.
 * Events/join order the interrupt poster; no timing-dependent sleeps. */
#include "kernel.h"
#include "xbox_memory_layout.h"
#include "recomp_types.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void probe_cli(void), probe_sti(void), probe_sgdt(void), probe_ljmp(void);
void probe_pushfd(void), probe_popfd(void);
static int failures, hooks, leave_cli;
static volatile LONG runs;
static uint8_t *memory;
static void check(int ok, const char *name)
{
    printf("%s %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok) failures++;
}
recomp_func_t recomp_lookup(uint32_t va) { (void)va; return NULL; }
recomp_func_t recomp_lookup_manual(uint32_t va) { (void)va; return NULL; }
void recomp_unimpl(const char *text, uint32_t va)
{
    (void)text; (void)va; hooks++;
}
static void config(const char *name, const char *value)
{
#ifdef _WIN32
    _putenv_s(name, value ? value : "");
#else
    if (value) setenv(name, value, 1); else unsetenv(name);
#endif
    xbox_IrqReloadConfig();
}
static void interrupt(void)
{
    InterlockedIncrement(&runs);
    if (leave_cli) xbox_Cli();
}
static DWORD WINAPI exit_with_cli(void *arg)
{
    (void)arg;
    xbox_Cli();
    xbox_PsTerminateSystemThread(0);
    return 1;
}
static DWORD WINAPI post(void *arg)
{
    int result;
    (void)arg;
    result = xbox_IrqPost(XBOX_IRQ_APU);
    if (result == XBOX_IRQ_GATED) {
        interrupt();
        xbox_DispatchGateLeave();
    } else if (result == XBOX_IRQ_UNGATED) {
        interrupt();
    }
    return 0;
}
static void post_and_join(void)
{
    HANDLE thread = CreateThread(NULL, 0, post, NULL, 0, NULL);
    check(thread != NULL, "interrupt poster created");
    if (!thread) return;
    check(WaitForSingleObject(thread, 5000) == WAIT_OBJECT_0,
          "interrupt poster finishes while IF is clear");
    CloseHandle(thread);
}
int main(int argc, char **argv)
{
    FILE *f;
    long size;
    void *xbe;
    if (argc != 2 || !(f = fopen(argv[1], "rb"))) return 2;
    fseek(f, 0, SEEK_END); size = ftell(f); rewind(f);
    if (size <= 0 || !(xbe = malloc((size_t)size))) return 2;
    if (fread(xbe, 1, (size_t)size, f) != (size_t)size) return 2;
    fclose(f);
    if (!xbox_MemoryLayoutInit(xbe, (size_t)size)) return 2;
    memory = (uint8_t *)(uintptr_t)g_xbox_mem_offset;
    g_esp = 0x20000;
    config("RECOMP_PRIVILEGED_INSTRUCTIONS", NULL);
    config("RECOMP_DISPATCH_GATE", NULL);
    config("RECOMP_IRQ_SAFE_FORCE", NULL);
    config("RECOMP_IRQ_SAFE_POINTS", NULL);
    check(!xbox_PrivilegedInstructionsOn(), "feature off by default");
    probe_cli(); probe_sti(); probe_sgdt(); probe_ljmp();
    check(hooks == 4 && xbox_IrqlRaisedCount() == 0,
          "default execution preserves all four port hooks and no mask");
    recomp_popfd(0x202u);
    config("RECOMP_PRIVILEGED_INSTRUCTIONS", "0");
    check(!xbox_PrivilegedInstructionsOn(), "explicit zero disables feature");
    /* Baseline on the same main runtime: the default port hook does not
     * mask a pending ISR at the gate holder's next kernel safe point. */
    config("RECOMP_DISPATCH_GATE", "1");
    xbox_IrqSetHandler(XBOX_IRQ_APU, interrupt);
    xbox_DispatchGateEnter();
    probe_cli();
    post_and_join(); xbox_IrqSafePoint();
    check(runs == 1, "baseline default hook permits delivery inside CLI region");
    xbox_DispatchGateLeave();
    InterlockedExchange(&runs, 0);
    config("RECOMP_PRIVILEGED_INSTRUCTIONS", "1");
    check(xbox_PrivilegedInstructionsOn(), "explicit one enables feature");
    check(xbox_DispatchGateOn() && xbox_IrqSafePointsOn(),
          "IF semantics require the gate and posted interrupt delivery");

    /* POPFD restores both IF and the owned mask, including nested saves. */
    probe_pushfd(); probe_cli();
    check(!(recomp_pushfd() & 0x200u) && xbox_IrqlRaisedCount() == 1,
          "CLI clears pushed IF and masks interrupts at PASSIVE");
    probe_pushfd(); probe_cli();
    check(xbox_IrqlRaisedCount() == 1, "repeated CLI is idempotent");
    probe_popfd();
    check(xbox_IrqlRaisedCount() == 1, "inner POPFD restores disabled IF");
    probe_popfd();
    check((recomp_pushfd() & 0x200u) && xbox_IrqlRaisedCount() == 0,
          "outer POPFD restores enabled IF and releases mask without STI");
    recomp_popfd(0x2u);
    check(xbox_IrqlRaisedCount() == 1, "POPFD can disable interrupts too");
    probe_sti(); probe_sti();
    check(xbox_IrqlRaisedCount() == 0, "repeated STI does not underflow mask");

    {
        xbox_KfRaiseIrql(2);
        probe_cli();
        xbox_KfLowerIrql(0);
        check(xbox_IrqlBlocksInterrupts() && xbox_IrqlCurrent() == 0,
              "CLI mask survives lowering IRQL");
        probe_sti();
        check(xbox_IrqlRaisedCount() == 0 && xbox_DispatchGateOwner() == 0,
              "STI releases remaining mask and gate");
        probe_cli();
        xbox_KfRaiseIrql(2);
        probe_sti();
        check(xbox_IrqlBlocksInterrupts() && xbox_IrqlCurrent() == 2,
              "STI preserves independent IRQL mask");
        xbox_KfLowerIrql(0);
        check(xbox_IrqlRaisedCount() == 0 && xbox_DispatchGateOwner() == 0,
              "final lower balances count and gate");
    }

    /* Reproduce the reviewed failure on main's actual post/safe-point path. */
    xbox_IrqSetHandler(XBOX_IRQ_APU, interrupt);
    config("RECOMP_IRQ_SAFE_FORCE", "1");
    config("RECOMP_IRQ_SAFE_MS", "0");
    probe_pushfd(); probe_cli();
    post_and_join(); post_and_join();
    xbox_IrqSafePoint();
    check(runs == 0, "CLI prevents delivery; forced timeouts stay disabled in this mode");
    probe_popfd();
    check(runs == 1 && xbox_IrqlRaisedCount() == 0 && xbox_DispatchGateOwner() == 0,
          "POPFD delivers pending interrupt and releases global mask and gate");
    post_and_join();
    check(runs == 2, "next device interrupt is delivered normally");
    xbox_DispatchGateEnter();
    post_and_join();
    leave_cli = 1;
    xbox_IrqSafePoint();
    leave_cli = 0;
    check((g_eflags & 0x200u) && xbox_IrqlRaisedCount() == 0,
          "posted ISR returning with CLI cannot leak its mask into caller");
    xbox_DispatchGateLeave();
    {
        HANDLE thread = CreateThread(NULL, 0, exit_with_cli, NULL, 0, NULL);
        check(thread && WaitForSingleObject(thread, 5000) == WAIT_OBJECT_0,
              "thread can terminate with IF clear");
        if (thread) CloseHandle(thread);
        check(xbox_IrqlRaisedCount() == 0 && xbox_DispatchGateOwner() == 0,
              "thread termination releases its IF mask and gate");
    }
    probe_ljmp();
    check(hooks == 5, "enabled CS reload falls through without port hook");
    /* Six bytes only; all unused GDT slots begin at zero. Writes through
     * the reported base persist across SGDT calls. */
    {
        uint16_t limit;
        uint32_t base, again;
        uint8_t *out = memory + g_esp + 6;
        memset(out - 1, 0xA5, 8);
        probe_sgdt();
        memcpy(&limit, out, 2); memcpy(&base, out + 2, 4);
        check(limit == 1023 && base && out[-1] == 0xA5 && out[6] == 0xA5,
              "SGDT writes exactly six bytes and a 128-slot table");
        check(MEM32(base) == 0 && MEM32(base + 4) == 0 &&
              MEM32(base + 8) == 0x0000FFFFu && MEM32(base + 12) == 0x00CF9B00u &&
              MEM32(base + 16) == 0x0000FFFFu && MEM32(base + 20) == 0x00CF9300u &&
              MEM32(base + 1020) == 0, "GDT has flat code/data and zero unused slots");
        MEM32(base + 8) = 0x12345678u;
        probe_sgdt(); memcpy(&again, out + 2, 4);
        check(base == again && MEM32(again + 8) == 0x12345678u,
              "GDT descriptor edits persist across SGDT calls");
    }
    xbox_MemoryLayoutShutdown();
    if (!xbox_MemoryLayoutInit(xbe, (size_t)size)) return 2;
    memory = (uint8_t *)(uintptr_t)g_xbox_mem_offset;
    g_esp = 0x20000;
    probe_sgdt();
    {
        uint32_t base;
        memcpy(&base, memory + g_esp + 8, 4);
        check(MEM32(base + 8) == 0x0000FFFFu,
              "new guest layout starts with a fresh GDT");
    }
    xbox_MemoryLayoutShutdown();
    free(xbe);
    return failures ? 1 : 0;
}
