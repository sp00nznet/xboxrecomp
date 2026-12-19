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
| Starting the `.exe`: not sure which switch | Let `py -3 -m tools.env_probe build\Release\my_game.exe --lock` ([PR #441](https://github.com/sp00nznet/xboxrecomp/pull/441), not merged yet) try them (30 s each). See [[Environment Variables]] |
| Playing, after minutes or hours | [6. Later](#6-later-minutes-or-hours-in) |
| I only have a crash address | [[Crash Address Cheat Sheet]] |
| Something *looks* broken but the game runs | [8. False alarms](#8-false-alarms-looks-broken-isnt) |

---

## 1. Setup

| Symptom | Cause | Fix |
|---|---|---|
| `'py' is not recognized` | No Windows Python Launcher (Microsoft Store Python, Linux, macOS) | Use `python` (Store) or `python3` (Linux/macOS) in place of `py -3` |
| `ModuleNotFoundError: capstone` | Capstone not installed, or installed into a different Python. Plain `pip` can belong to another Python than `py -3` | `py -3 -m pip install capstone` (installs into the Python the tools run on) |
| `No module named tools` (or `tools.seed_from_log`, …) | Running from the wrong folder, e.g. your game folder | Run every `py -3 -m tools.…` command from the **xboxrecomp root**. Pass your game's files (log, XBE, JSON) as paths; they can live anywhere |
| Linux/macOS build can't find SDL2 or epoxy | Build deps missing | Linux: `bash tools/linux/install_deps.sh` · macOS: `bash tools/macos/setup.sh` |
| `bash: buildReleasemy_game.exe: command not found` | Windows path (`\`) typed in Git Bash. `\` is an escape there, so the path became one word. The game never ran | In Bash use `/` and `./`: `cd build/Release && ./my_game.exe 2> stderr.txt`. Or use PowerShell 7 / cmd. See [Which shell](#which-shell-should-i-use) |
| `pytest tools/` shows skips | No C compiler / no 32-bit MSVC on `PATH` | Expected. Tests **skip, not fail** without one. Add clang to `PATH`, or run `py -3 -m tools.conformance` |

### Which shell should I use?

**PowerShell 7 (`pwsh`) or cmd for building and running.** The toolkit is Windows-first (MSVC, `py -3`, Windows paths).

- **Get PowerShell 7:** `winget install -e --id Microsoft.PowerShell`. Open it by typing `pwsh`.
- **Not sure which one you have open?** Run `$PSVersionTable.PSVersion`. `5.1` = old Windows PowerShell. `7.x` = PowerShell 7.
- **Avoid Windows PowerShell 5.1 for saving logs.**
  - Its `2>` saves the file as **UTF-16**. The log tools find nothing in it (tested with `seed_from_log` and `doctor.py`).
  - It also adds `NativeCommandError` lines to the log. *(General PowerShell behaviour, not from the xboxrecomp docs.)*
- **The "Developer PowerShell for VS" shortcut usually opens 5.1.** You don't need it: with the default Visual Studio generator, CMake finds MSVC by itself.
- **cmd.exe** saves stderr cleanly too.
- **Git Bash:** keep it for the toolkit's `.sh` scripts only (e.g. `tools/ghidra_naming/run_ghidra.sh`).
- PowerShell `$env:` variables last until you close the window. Clear one with `$env:NAME = $null`.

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
| `seed_from_log` says `No seedable addresses in the log.` | Log saved as **UTF-16** (Windows PowerShell 5.1 `2>`). The tool reads it as plain text, so nothing matches, and it exits without an error. Tested: UTF-8 copy finds every address, UTF-16 copy finds none. `doctor.py --runtime-log` misses them too. Also possible: an old log from a run that never started | Check the encoding in Notepad (bottom-right). If `UTF-16 LE`: re-run the game under `pwsh` or cmd, or convert: `Get-Content stderr.txt \| Set-Content -Encoding utf8 stderr_utf8.txt`. Use `--dry-run` first to see the candidates |
| `seed_from_log` finds fewer seeds than failed addresses | It drops addresses that aren't in a code section or don't decode as a function | Expected. Seeding data breaks the build worse than a missing function |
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
| Only `.obj` files in a `*.dir` folder (e.g. `xbox_kernel.dir`) | That's CMake/MSBuild's temp build folder: one `.obj` per `.c`, later packed into a `.lib` | **Normal.** Source is still in `src/`. Edit there. The `.dir` folder can be deleted; the next build remakes it |
| Build very slow / huge objects | Normal: millions of lines of C | Use Release. Template already sets `/bigobj` |
| PC runs out of memory while building (Task Manager: one `cl.exe` at 10 GB+) | One generated file makes the MSVC optimiser use huge memory, not just huge time | Build that file at `/Od`: add its name to `slow_chunks.txt`. `tools.build_watch` ([PR #429](https://github.com/sp00nznet/xboxrecomp/pull/429), not merged yet) does it for you: it stops a compiler past 6 GB (`--max-gb`) |
| Build uses one CPU core | MSVC compiles one file at a time without `/MP`. `cmake --build --parallel` only runs separate projects side by side | Add `/MP` next to `/bigobj` in your game's `CMakeLists.txt` |
| Everything compiles in minutes, then one `recomp_NNNN.c` takes hours | One generated function the MSVC optimiser chokes on | Re-run `tools.recomp` with `--split-functions 1000`: it cuts huge functions into chunks that compile in seconds (ten games built in 1–4 min, see [function splitting](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/technical/function-splitting.md)). Marvel Nemesis without it: one file took 2.5 h. Still one slow file? Build only that file at `/Od`: `set_source_files_properties(src/recomp/gen/recomp_NNNN.c PROPERTIES COMPILE_OPTIONS /Od)` |

---

## 4. First run (boot)

| Symptom | Cause | Fix |
|---|---|---|
| Double-click the `.exe`: busy cursor, then **nothing**, no window | The template opens no window unless `RECOMP_FB_WINDOW` is set. It's a Windows GUI app, so a double-click also throws stderr away and crashes are invisible | Run from a terminal, with a window and a log: see [first run command](#first-run-command) |
| **Exits cleanly after two kernel calls** | Thread start routine has no dispatch entry. Most common "built and did nothing" | `py -3 -m tools.seed_from_log run.log game/default.xbe --functions … --seeds …`, re-run disasm with `--seed-functions`, lift again |
| Quits at 0 s with `[EXIT] HalReturnToFirmware routine=2`, after `DVD READ DVD STRUCTURE` lines | The game checks the disc (XAPI media check). Zeros fail it, and it reboots | `RECOMP_DVD_STRUCTURE=1` ([PR #427](https://github.com/sp00nznet/xboxrecomp/pull/427), not merged yet) answers like a real drive, security sector included |
| Game shows **"There's a problem with the disc you're using"** (dirty-disc screen) | The game expects a disc read to still be in progress when the call returns. The toolkit finishes it at once | `RECOMP_ASYNC_IO=1` |
| `[ICALL] Failed to resolve VA 0x…` **between** functions | Function reached only through a pointer (callback, vtable, thread). A missed **thread** start looks like a stall, not a crash: the thread ends at birth and the game waits forever for work it was meant to do (seen: a few frames, then a loading loop polling a file read that is never issued) | Seed it. Confirm in Ghidra first. See [pointer-only](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/pipeline/02-disassembly.md#reached-only-through-a-pointer) |
| Many `[ICALL] Failed to resolve VA` that all land in **library sections** (`DSOUND`, `D3D`, `XPP`, …), then a crash | *Likely cause (not proven per game):* disasm ran with `--text-only`, as GETTING_STARTED Step 3 does. It sweeps only `.text`, so library functions reached only through a pointer are never found. Direct-call targets there still are, so a few library addresses may work. The skipped init calls probably cause the crash | Match each VA to the section table at the top of stderr. Check the disasm output for `Warning: N call target(s) into unswept code section NAME`. Re-run disasm **without** `--text-only` (or with `--extra-sections NAME,…`), then do the [ICALL fix loop](Debugging#the-icall-fix-loop). Don't debug the crash until the ICALLs are gone |
| `[ICALL] Failed to resolve VA` **inside** a function | Two functions merged, or a jump table the lifter missed (`memcpy`/`memmove`) | See [merged](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/pipeline/02-disassembly.md#back-to-back-functions-merged) and [missed tables](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/pipeline/04-lifting.md#tables-the-pattern-match-misses) |
| `[KERNEL] WARNING: no bridge for ordinal N (slot S), returning 0` | The game calls a kernel function the bridge doesn't have yet | In `src/kernel/kernel_bridge.c`: add a `bridge_…` function, a case in `bridge_for_ordinal()`, and its argument size in `stdcall_args_for_ordinal()`. A missing argument size also corrupts the stack; stderr warns about it. See [[Contributing]] |
| `Failed to load default.xbe` box, `Cannot open XBE: …` in stderr, or game files not found | `YOUR_GAME_XBE_PATH` and `YOUR_GAME_DIR` are relative to the **folder you run from**, not the `.exe`'s folder. A double-click runs from the `.exe`'s folder; a terminal runs from wherever you are | `cd` into the folder that holds your `game` folder, then run. From Git Bash use `cd E:/game`, not `cd /e/game` |
| `RECOMP_MISSING_FILES` lists files | Game asked for files that aren't there | Copy the full extracted disc, not only `default.xbe` |
| Every file open fails: stderr shows `[FILE] ?` (newer toolkits: `[FILE] unreadable name:`), and `RECOMP_EXT_VMA=1` is on | The game keeps its file names in memory it committed above the RAM mirrors. Older toolkits read a game's pointers only from RAM, so every name was refused and the open answered "path not found" | Update the toolkit ([PR #435](https://github.com/sp00nznet/xboxrecomp/pull/435), not merged yet). If it still happens, the `[FILE] unreadable name:` line gives the name's addresses and the calling function. Seen in X-Men Legends: black screen before, legal splash after |
| Crash at `0x00000000` | A global pointer never got set (init was stubbed or failed) | Trace back to the function that should set it. Fix that, not the reader. More ranges: [[Crash Address Cheat Sheet]] |
| Crash at `0xFD……` | GPU (NV2A) register access, and the register area failed to map | Look for `WARNING: NV2A aperture` at startup. The toolkit maps this area as plain memory, so it should not crash |
| Crash at `0xFE8……` | Audio (APU) or other chipset register access that wasn't handled | Your crash handler must call `xbox_VehMmioFault` first (current template does). Then try `RECOMP_AC97_READY=1`. See [[Crash Address Cheat Sheet]] |
| `SKIP-READ` in stderr | Read from unmapped memory | Check mirror views. Often a host pointer used as an Xbox address |
| Override in `recomp_manual.c` is ignored | You wrapped it (`sub_X_gen`) | **Replace** it: define `sub_X` itself. See [replace, don't wrap](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/pipeline/05-runtime.md#replace-dont-wrap) |
| Override's return value "doesn't stick" | Hand-written `extern uint32_t g_eax;` (wrong variable) | `#include "recomp_types.h"` and delete your own `extern`s |
| CRT duplicates `NtCurrentThread()` forever | Negative pseudo-handle widened wrong | Fixed in current toolkit. Update your submodule. See [pseudo-handles](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/technical/kernel-replacement.md#pseudo-handles-are-negative) |

### First run command

Opens a window, turns on the watchdog and saves the log.

- Run it from the folder that holds your **`game`** folder. The example assumes `game` sits next to the `.exe`, in `build\Release`.
- Your `.exe` is named after `project()` in your game's CMakeLists. `my_game` is a placeholder.

**PowerShell 7 (`pwsh`):**
```powershell
cd build\Release
$env:RECOMP_FB_WINDOW = "1"
$env:RECOMP_WATCHDOG_SECS = "10"
.\my_game.exe 2> stderr.txt
```

**cmd:**
```bat
cd build\Release
set RECOMP_FB_WINDOW=1
set RECOMP_WATCHDOG_SECS=10
my_game.exe 2> stderr.txt
```

**Git Bash:**
```bash
cd build/Release
RECOMP_FB_WINDOW=1 RECOMP_WATCHDOG_SECS=10 ./my_game.exe 2> stderr.txt
```

---

## 5. Hangs and black screens

| Symptom | Cause | Fix |
|---|---|---|
| Window frozen, CPU at 100% | Spin-wait on a GPU register that's always 0 | Find the wait with `RECOMP_WATCHDOG_SECS=10`; stub it in `recomp_manual.c` |
| **Runs, never draws a frame** | A startup probe failed (often audio) and the game skipped its whole init | Try `RECOMP_AC97_READY=1`. Then `RECOMP_NV2A_TRACE=1`, `RECOMP_PB_EXEC=1`. See [never draws](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/pipeline/06-debugging.md#runs-never-draws-a-frame) |
| Thread stuck waiting | A wait that never returns | `RECOMP_WAIT_LOG=1` names the handle of a wait that lasted 500 ms or more, **once it returns**. For a wait that never returns, add `RECOMP_WATCHDOG_SECS=10`: the watchdog lists every thread still in a wait (`[WAIT] still blocked: … handle=… for N ms`), with [PR #433](https://github.com/sp00nznet/xboxrecomp/pull/433) (not merged yet). Without it the watchdog lists no waits; use the watchdog's `esp` and the `GS` stack dump instead |
| Watchdog `esp` never moves, return addresses are in the `D3D` section, a register holds `0x8000xxxx` | D3D waits for the GPU to "catch up" (a loop comparing `device+0x2C` with `*(device+0x30)`). No real GPU consumes the pushbuffer, so it never does | **No hand code:** `py -3 -m tools.d3d_wait game\default.xbe` ([PR #442](https://github.com/sp00nznet/xboxrecomp/pull/442), not merged yet) prints the device pointer; set `RECOMP_D3D_DEVICE=<va>` with `RECOMP_PB_EXEC=1` and `RECOMP_AC97_READY=1` (`env_probe` finds and tries this set itself). By hand instead: replace the title's fence wait (`D3D_BlockOnTime`) in `recomp_manual.c` and point `device+0x30` at `device+0x2C` on every call. See [D3D8LTCG device context](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/technical/d3d8ltcg-device-context.md#the-same-loop-in-other-titles). With `RECOMP_PB_EXEC=1`, use the semaphore version on that page instead. Seen in X-Men Legends and Marvel Nemesis. Game with its **own** D3D (`d3d_wait` finds nothing): read the two offsets off its spin loop and set `RECOMP_D3D_DEVICE=<va>:<put>:<get>` |
| Crash right after the GPU wait is fixed, inside the `DSOUND` library (`eax=0xFFFFFFEC`, `esi=0`) | Past its GPU wait the game creates DirectSound. With no audio codec it fails, and the library crashes releasing the half-built object | `RECOMP_AC97_READY=1` |
| Black or frozen screen in the **intro movie**: the last file in stderr is a `.xmv`, `.bik`, `.sfd` or `.wmv` | The movie player waits for a frame to be decoded or shown, and that path doesn't work here yet | `RECOMP_SKIP_MOVIES=1` ([PR #432](https://github.com/sp00nznet/xboxrecomp/pull/432), not merged yet) reports the movies as missing; most games skip them and go on. Two test games reached their title screen this way |
| Title screen stays **black**, though the game opens its files and keeps drawing | A big allocation (the title art) was refused. The toolkit's heap doesn't reuse freed memory unless told to | `RECOMP_HEAP_RECLAIM=1`. `env_probe` now spots this: it scores how much of the last frame isn't black |
| Game opens the same file again and again (stderr shows a sharing violation) | It opens a file it is still reading, with a share mode Windows refuses. The Xbox disc never checks sharing | Fixed in the toolkit: read-only opens now share everything. Update your SDK copy |
| Loading (or a movie) stops right after a file read finished | The game marks a request busy *after* it starts the read, then waits for the read's "done" callback to clear it. The toolkit ran that callback inside the read, before the flag was set, so it stays busy forever | `RECOMP_IO_APC_DEFER=1` ([PR #431](https://github.com/sp00nznet/xboxrecomp/pull/431), not merged yet) runs the callback at the game's next wait, as a real Xbox does |
| LOADING screen animates for ever, even with `RECOMP_IO_APC_DEFER=1`. The watchdog shows a thread in `KeWaitForSingleObject` (or, without `RECOMP_TITLE_KEVENTS`, D3D calling it over and over and getting `0xC0000001`) | D3D waits on an event that its GPU interrupt sets: at startup for vblank, and later for a "signal me" software method it writes into the pushbuffer when it thinks the GPU is far behind. None of that happens unless four switches are on together | `RECOMP_PB_WALK=dma` + `RECOMP_TITLE_KEVENTS=1` + `RECOMP_PGRAPH_TRAP=1` + `RECOMP_VBLANK=1`, with `RECOMP_IO_APC_DEFER=1`. Each one alone shows nothing or hangs, so `env_probe` tries them as one candidate. Van Helsing went from its LOADING screen to the main menu with all five; dropping any one stops it again |
| `Present` never returns (D3D8 3925) | Flip uses a software interrupt | `RECOMP_PGRAPH_TRAP=1` (Windows) |
| Waits at boot for network | Fake cable "plugged in", no network card | `RECOMP_ETH_LINK=0` |
| Stall far from the cause | Code hit an unresolved stub | `RECOMP_STUB_LOG=1` shows each stub the first time it runs |
| A pad script (`RECOMP_PAD_SCRIPT`) presses nothing: the game sits on its "Press START" screen | Test input goes through the toolkit's USB pad model, which is off by default | Add `RECOMP_USB=1`. `env_probe` tries it for you when the script's first press comes late in the run |
| `env_probe` keeps a late set of switches, yet the game still stops at the same screen | Its long runs were judged by how long the window lived, and a window lives on with a frozen frame | Fixed in the toolkit: a long run now needs a lit frame and no fewer files opened or threads started. Run `env_probe` again |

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
| A Steam Controller (or another pad XInput can't see) does nothing, or works only with the Xbox pad unplugged | XInput owns port 0 whenever it sees a pad (Steam's virtual pad counts), and a controller is looked for only at start | `RECOMP_HID=auto` ([PR #439](https://github.com/sp00nznet/xboxrecomp/pull/439), not merged yet): finds known controllers, also one switched on mid-game, and the pad you used last drives the game. See [[Environment Variables]] |
| Wrong results after a divide by zero | A crash handler swallowed it before the game's own `__except` | Never catch divide-by-zero in the crash handler. See [division by zero](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/pipeline/06-debugging.md#division-by-zero) |

---

## 7. Crash address cheat sheet

**Moved to its own page: [[Crash Address Cheat Sheet]].** It shows how to read a crash report, and what every address range means.

---

## 8. False alarms (looks broken, isn't)

| You see | Why it's fine | When to worry |
|---|---|---|
| `xbox_kernel.log` starts with many `Unresolved kernel ordinal N`, mostly **ordinal 0**, and `Thunk table: X/378 resolved` | That log comes from an **older native table** (`xbox_resolve_ordinal()` in `kernel_thunks.c`). Game code doesn't use it. Its init loop runs all 378 slots. Slots past your game's import count read a fallback list that is mostly zeros, so they log as "ordinal 0". A few real ordinals can show too: the bridge has them, the old table doesn't | Check **stderr** instead: `Kernel thunk bridge: N/N resolved (… bridged, … stub)`. Worry only if stderr shows `[KERNEL] WARNING: no bridge for ordinal N (slot S), returning 0` |
| `t:\$u\contentmeta.xbx` not found | Normal on a first run: no save data yet | Not a boot blocker by itself |
| `NtFsControlFile(0x90020) - stub` returning `0xC00000BB` | `0x90020` is FSCTL_DISMOUNT_VOLUME. Sent when a game formats its cache partition. The stub says "not supported" and boot goes on | Not a boot blocker by itself |
| Hundreds of file opens fail with `ERROR_FILE_NOT_FOUND` (icons, override archives such as a root `.BIG`, `contentmeta.xbx`) | Games probe for optional files, often in several folders. One game had about 290 misses and still reached its title screen | The game stops right after a miss, or `RECOMP_MISSING_FILES=all` lists a file that is on your disc |

Game code reaches the kernel through the **bridge** (`src/kernel/kernel_bridge.c`, synthetic addresses at `0xFE000000 + slot*4`). See [kernel-replacement.md](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/technical/kernel-replacement.md).
