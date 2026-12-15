# Common Issues and Fixes

> **Level:** Everyone · **Use:** look up your error · New words? See the [[Glossary]].

**Find your symptom, read the fix.** Sorted by when it happens: setup → pipeline → build → first run → later.

Still stuck? Check [[Debugging]] for the method, or ask in the [Discord](https://discord.gg/CRpzGWZFcu).

## Stuck? Start here

| It failed while… | Go to |
|---|---|
| Installing tools | [1. Setup](#1-setup) |
| Running `py -3 -m tools…` | [2. Pipeline](#2-pipeline-python-steps) |
| Running cmake or compiling | [3. Build](#3-build) |
| Starting the `.exe`: crash or error | [4. First run](#4-first-run-boot) |
| Starting the `.exe`: frozen or black screen | [5. Hangs](#5-hangs-and-black-screens) |
| Playing, after minutes or hours | [6. Later](#6-later-minutes-or-hours-in) |
| I only have a crash address | [7. Crash addresses](#7-crash-address-cheat-sheet) |

---

## 1. Setup

| Symptom | Cause | Fix |
|---|---|---|
| `'py' is not recognized` | No Windows Python Launcher (Microsoft Store Python, Linux, macOS) | Use `python` (Store) or `python3` (Linux/macOS) in place of `py -3` |
| `ModuleNotFoundError: capstone` | Capstone not installed | `pip install capstone` |
| `No module named tools` | Running from the wrong folder | Run every `py -3 -m tools.…` command from the **xboxrecomp root** |
| Linux/macOS build can't find SDL2 or epoxy | Build deps missing | Linux: `bash tools/linux/install_deps.sh` · macOS: `bash tools/macos/setup.sh` |
| `pytest tools/` shows skips | No C compiler / no 32-bit MSVC on `PATH` | Expected. Tests **skip, not fail** without one. Add clang to `PATH`, or run `py -3 -m tools.conformance` |

---

## 2. Pipeline (Python steps)

| Symptom | Cause | Fix |
|---|---|---|
| disasm can't find the section layout | Step 2 run without `--json`, or file renamed | Re-run `tools.xbe_parser … --json game_files/default_analysis.json`. Name must be `<xbe name>_analysis.json`, beside the XBE |
| A code section shows `funcs=0` | Library code (movies, middleware) reached only through a table | Name it in `--extra-sections`, or drop `--text-only`. See [library sections](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/pipeline/02-disassembly.md#library-sections-with-no-functions-at-all) |
| Every signature is `cdecl`, 0 params | Skipped `abi_analysis` | Run `py -3 -m tools.abi_analysis game_files/default.xbe -v` before lifting |
| Ghidra names don't show in the C | Names merged **after** lifting | Run `ghidra_naming` + `merge_names.py --apply` **before** `tools.recomp` |
| Lifted code ended up in xboxrecomp | No `--gen-dir` | Re-run `tools.recomp` with `--gen-dir ../mygame/src/recomp/gen` |
| Generated C has `/* mnemonic */` comments | Instruction the lifter doesn't handle yet | Grep for them. Override that function, and report it (see [[Contributing]]) |
| Compiler killed / out of memory | `--split` too large (one file can hit 250 MB) | Use `--split 250`. On Linux check `dmesg` for the OOM killer |

---

## 3. Build

| Symptom | Cause | Fix |
|---|---|---|
| Got `.lib` files, no `.exe` | Built **xboxrecomp** instead of your game | Build from your **game folder**. xboxrecomp only makes libraries |
| `C1083: Cannot open include file: 'recomp_types.h'` | Lifting (step 7) didn't finish | Re-run `tools.recomp`; look for the `wrote …/recomp_types.h` line |
| `MSB1008: Only one project can be specified` | Git Bash turned `/m` into `M:/` | Use `cmake --build build --parallel`, or set `MSYS_NO_PATHCONV=1` |
| `C2065: 'dr2': undeclared identifier` (or `cr0`) | Data was disassembled as code | Stub that address in `recomp_manual.c`. See [privileged registers](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/pipeline/04-lifting.md#privileged-registers) |
| `LNK2001: unresolved external symbol recomp_abi_violation_log` | `RECOMP_ABI_CHECK` set only on your target | Use `add_compile_definitions(RECOMP_ABI_CHECK=1)` **before** `add_subdirectory`. See [both halves](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/pipeline/05-runtime.md#recomp_abi_check-needs-both-halves) |
| `warning C4717: recursive on all control paths` | A no-return call swallowed the next function (often the CRT thread start) | Seed the swallowed function and re-run disasm. See [no-return call](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/pipeline/02-disassembly.md#a-no-return-call-swallows-the-next-function) |
| Build very slow / huge objects | Normal: millions of lines of C | Use Release. Template already sets `/bigobj` |

---

## 4. First run (boot)

| Symptom | Cause | Fix |
|---|---|---|
| **Exits cleanly after two kernel calls** | Thread start routine has no dispatch entry. Most common "built and did nothing" | `py -3 -m tools.seed_from_log run.log game/default.xbe --functions … --seeds …`, re-run disasm with `--seed-functions`, lift again |
| `[ICALL] Failed to resolve VA 0x…` **between** functions | Function reached only through a pointer (callback, vtable, thread) | Seed it. Confirm in Ghidra first. See [pointer-only](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/pipeline/02-disassembly.md#reached-only-through-a-pointer) |
| `[ICALL] Failed to resolve VA` **inside** a function | Two functions merged, or a jump table the lifter missed (`memcpy`/`memmove`) | See [merged](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/pipeline/02-disassembly.md#back-to-back-functions-merged) and [missed tables](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/pipeline/04-lifting.md#tables-the-pattern-match-misses) |
| `[KERNEL] Unimplemented ordinal N` | Kernel function not built yet | Implement it in `src/kernel/`, register in `kernel_thunks.c`. See [[Contributing]] |
| Can't find game files | Data not next to the `.exe`, or wrong working folder | Put data where `YOUR_GAME_DIR` points (relative to the `.exe`). From Git Bash use `cd E:/game`, not `cd /e/game` |
| `RECOMP_MISSING_FILES` lists files | Game asked for files that aren't there | Copy the full extracted disc, not only `default.xbe` |
| Crash at `0x00000000` | A global pointer never got set (init was stubbed or failed) | Trace back to the function that should set it. Fix that, not the reader |
| Crash at `0xFD……` | GPU (NV2A) register access | Make sure the crash handler is installed before any lifted code runs |
| Crash at `0xFE……` | Audio (APU) register access | Init the APU and MMIO hooks; try `RECOMP_AC97_READY=1` |
| `SKIP-READ` in stderr | Read from unmapped memory | Check mirror views. Often a host pointer used as an Xbox address |
| Override in `recomp_manual.c` is ignored | You wrapped it (`sub_X_gen`) | **Replace** it: define `sub_X` itself. See [replace, don't wrap](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/pipeline/05-runtime.md#replace-dont-wrap) |
| Override's return value "doesn't stick" | Hand-written `extern uint32_t g_eax;` (wrong variable) | `#include "recomp_types.h"` and delete your own `extern`s |
| CRT duplicates `NtCurrentThread()` forever | Negative pseudo-handle widened wrong | Fixed in current toolkit. Update your submodule. See [pseudo-handles](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/technical/kernel-replacement.md#pseudo-handles-are-negative) |

---

## 5. Hangs and black screens

| Symptom | Cause | Fix |
|---|---|---|
| Window frozen, CPU at 100% | Spin-wait on a GPU register that's always 0 | Find the wait with `RECOMP_WATCHDOG_SECS=10`; stub it in `recomp_manual.c` |
| **Runs, never draws a frame** | A startup probe failed (often audio) and the game skipped its whole init | Try `RECOMP_AC97_READY=1`. Then `RECOMP_NV2A_TRACE=1`, `RECOMP_PB_EXEC=1`. See [never draws](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/pipeline/06-debugging.md#runs-never-draws-a-frame) |
| Thread stuck waiting | A wait that never returns | `RECOMP_WAIT_LOG=1` names the handle. Find what should signal it |
| `Present` never returns (D3D8 3925) | Flip uses a software interrupt | `RECOMP_PGRAPH_TRAP=1` (Windows) |
| Waits at boot for network | Fake cable "plugged in", no network card | `RECOMP_ETH_LINK=0` |
| Stall far from the cause | Code hit an unresolved stub | `RECOMP_STUB_LOG=1` shows each stub the first time it runs |

> A shim that just makes a wait return usually **moves** the stall. Find the probe that failed.

---

## 6. Later (minutes or hours in)

| Symptom | Cause | Fix |
|---|---|---|
| Slows to ~1 FPS after a few minutes | Old 32-bit call counter wrapped, logging every call | Fixed in current toolkit. Update. See [counters](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/technical/kernel-replacement.md#counters-outlive-32-bits) |
| Out of memory as heap grows | Wrong error code stopped the CRT heap growing | Fixed in current toolkit. See [heap 487](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/technical/kernel-replacement.md#the-heap-grows-only-on-487) |
| Crash after 30+ minutes | Stack leak from failed ICALLs | Fix the failing ICALLs. Use `RECOMP_ICALL_SAFE` for stdcall call sites. Watch `g_esp` |
| Stack overflow | Recursive indirect calls burn the **native** stack | Raise native stack size in linker, or stub one function in the loop |
| File names / strings turn to garbage | Game writes into `.rdata` | Read those strings from the original XBE copy. See [.rdata](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/technical/memory-layout.md#rdata-string-corruption) |
| Wrong results after a divide by zero | A crash handler swallowed it before the game's own `__except` | Never catch divide-by-zero in the crash handler. See [division by zero](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/pipeline/06-debugging.md#division-by-zero) |

---

## 7. Crash address cheat sheet

| Crash address | Likely cause |
|---|---|
| `0x00000000`–`0x0000FFFF` | NULL pointer |
| `0x00010000`–`0x00780000` | Xbox code/data; uninitialized global |
| `0x00780000`–`0x00F80000` | Stack corruption or overflow |
| `0x00F80000`–`0x04000000` | Heap; failed or stale allocation |
| `0x76XXXXXX` | Mirror view that Windows wouldn't map |
| `0x80000000`+ | Code expects kernel memory |
| `0xFD000000`+ | NV2A GPU registers |
| `0xCDCDCDCD` | Uninitialized heap (MSVC debug fill) |
| `0xDDDDDDDD` | Freed heap (MSVC debug fill) |
| Garbage like `0x1C45BA68` as a call target | Corrupted vtable |

Source: [06-debugging.md](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/pipeline/06-debugging.md#memory-access-violations).
