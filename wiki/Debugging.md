# Debugging

> **Level:** Intermediate · **Read:** 6 min · New words? See the [[Glossary]].

**The first run crashes. Every time.** Each crash tells you the next thing to fix. Looking up a specific error? Go to [[Common Issues]].

## The fix loop

1. **Run** the game. Save stderr: `mygame.exe 2>stderr.txt`
2. **Read stderr.** Look for `[ICALL]`, `[KERNEL]`, `SKIP-READ`, crash dumps.
3. **Was it an indirect call to garbage?** Check the ICALL trace. Yes → find the bad vtable or missing function.
4. **No?** Check the crash address against the [cheat sheet](Common-Issues#7-crash-address-cheat-sheet).
5. **Find the guest function** that crashed (map file, `symbolize.py`, `stackwalk.py`).
6. **Read its generated C.** What was it trying to do? Which globals does it need?
7. **Apply the smallest fix:**
   - Stub it (not needed yet)
   - Guard the one bad call
   - Initialize the missing global (if the root cause is clear)
   - Override the whole function
8. **Rebuild. Repeat.**

## Your tools

| Tool | Use it for |
|---|---|
| **Crash handler (VEH)** | Prints fault address, all Xbox registers, recent indirect calls |
| **ICALL trace** | Last 16 indirect call targets. A garbage one is your culprit |
| **ICALL fail log** | `[ICALL] Failed to resolve VA` + caller address |
| **`tools/doctor.py`** | One report of what's unsupported. `py -3 tools/doctor.py --runtime-log game.log` |
| **`tools/seed_from_log`** | Turns a run's missed addresses into seeds for disasm |
| **`tools/symbolize.py`** | Host crash address → guest function (needs your `.map`) |
| **`tools/stackwalk.py`** | Raw guest stack dump → backtrace |
| **`RECOMP_*` switches** | Watchdog, wait log, stub log, watches. See [[Environment Variables]] |
| **Ghidra headless** | "Is this address really a function?" See [Triage without the GUI](https://github.com/sp00nznet/xboxrecomp/blob/main/tools/ghidra_naming/README.md#triage-without-the-gui) |
| **xemu GDB stub** | Compare against an emulator. See [xemu-debugging.md](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/technical/xemu-debugging.md) |

## Manual overrides

Put hand-written replacements in your game repo's `src/recomp_manual.c`:

```c
#include "recomp_types.h"      /* always: the real thread-local registers */

void sub_001A3F50(void) {      /* same name = replaces it everywhere */
    /* Reads GPU registers we don't emulate yet. Pretend success. */
    g_eax = 1;
    g_esp += 4;                /* pop the return address, as the original 'ret' did */
}
```

Rules:
- **Replace, don't wrap.** Define `sub_X`. A `sub_X_gen` wrapper is never reached by generated code.
- **Clean the stack like the original.** `ret 8` → `g_esp += 12`.
- **Include `recomp_types.h`.** A hand-written `extern uint32_t g_eax;` is the wrong variable.

## Map file

Build with a linker map. A host address like `0x00007FF6A1234567` minus the image base → look it up in the `.map` → recompiled function name → Xbox VA.

## Debugger (cdb / WinDbg)

Guest registers are thread-local. Read them like this:

```
r? @$t1 = &mygame!g_esp
r  @$t0 = poi(mygame!g_xbox_mem_offset)
dd @$t0+dwo(@$t1) L40          $$ guest stack
```

- Use `dwo()`, not `poi()` (guest values are 32-bit)
- `@ecx` etc. are **host** registers; the guest's are `g_*`
- Switch thread (`~Ns`) first

## ABI checker

Build with `RECOMP_ABI_CHECK` to log functions that break calling rules. A few CRT helpers (`__SEH_prolog`, `__SEH_epilog`, `_chkstk`, `_aulldvrm`, `_trandisp`) always show up. That's correct. Anything else is a real bug. See [06-debugging.md](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/pipeline/06-debugging.md#reports-recomp_abi_check-always-gives).

## Habits that save hours

- **One crash at a time.** Don't try to understand the whole game first.
- **Log, but rate-limit.** First N hits, then every 1000th.
- **Keep a fix log.** Symptom → cause → fix → what changed.
- **Diagnose before shimming.** Making a wait return usually just moves the stall.
- **Games are tough.** They keep running with lots stubbed. Use that.

## Read next

- [06-debugging.md](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/pipeline/06-debugging.md) — full guide
- [indirect-calls.md](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/technical/indirect-calls.md) — the hardest part
- [lessons-learned.md](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/technical/lessons-learned.md) — mistakes to skip
- [docs/INDEX.md — By Symptom](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/INDEX.md#by-symptom)
