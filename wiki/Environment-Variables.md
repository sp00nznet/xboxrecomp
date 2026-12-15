# Environment Variables (cheat sheet)

> **Level:** Intermediate · **Use:** reference · New words? See the [[Glossary]].

**Most-used `RECOMP_*` switches.** Almost all are **off** by default. Set them only for the game that needs them.

Full list (70+), with defaults and source files: [environment-variables.md](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/runtime/environment-variables.md).

## How to set one

| Shell | Example |
|---|---|
| Windows cmd | `set RECOMP_WAIT_LOG=1` then run the `.exe` |
| PowerShell | `$env:RECOMP_WAIT_LOG=1` (lasts until you close the window; clear with `$env:RECOMP_WAIT_LOG=$null`) |
| Git Bash / Linux / macOS | `RECOMP_WAIT_LOG=1 ./mygame` |

Saving a log? Use PowerShell 7 or cmd. **Windows PowerShell 5.1** saves `2>` as UTF-16, which the log tools can't read. See [Which shell](Common-Issues#which-shell-should-i-use).

## First run

| Variable | What it does |
|---|---|
| `RECOMP_FB_WINDOW=1` | Opens a window showing the frame buffer. **Off by default: no window without it.** On Windows *any* value turns it on, even `0`. To turn it off, remove it |
| `RECOMP_WATCHDOG_SECS=10` | Good starting value while bringing a game up (see below) |

## Finding why it's stuck

| Variable | What it does |
|---|---|
| `RECOMP_WATCHDOG_SECS=N` | Dumps registers + guest stack if no progress for N seconds. Names the wait |
| `RECOMP_WAIT_LOG=1` | Logs every wait that timed out or took 500 ms+ |
| `RECOMP_STUB_LOG=1` | Logs each unresolved stub the first time it runs |
| `RECOMP_UNIMPL_TRAP=1` | Stops at the first untranslated instruction reached |
| `RECOMP_WATCH=<va>` | Shows which guest code writes that address |
| `RECOMP_KERNEL_LOG_BUDGET=N` | How many kernel-call log lines to keep (default 200) |
| `RECOMP_TRAP_NULL` | Makes NULL reads fault right away |
| `RECOMP_MISSING_FILES=all` | Lists every file the game asked for and didn't find |

## Getting past boot

| Variable | What it does |
|---|---|
| `RECOMP_AC97_READY=1` | Says the audio chip is ready. Fixes games that skip init when audio fails |
| `RECOMP_ETH_LINK=0` | Reports no network cable. Skips DHCP waits |
| `RECOMP_CMDLINE=<text>` | Passes a command line to the game |
| `RECOMP_SAVE_DIR=<dir>` | Where saves go (absolute path) |

## Graphics

| Variable | What it does |
|---|---|
| `RECOMP_PB_EXEC=1` | Runs the game's GPU pushbuffer (for titles with static XDK D3D) |
| `RECOMP_NV2A_TRACE` | Shows whether the GPU queue moves at all |
| `RECOMP_PGRAPH_TRAP=1` | Needed for D3D8 3925 flips (Windows) |
| `RECOMP_VBLANK[=paced]` | Raises vblank interrupts |
| `RECOMP_FB_DUMP=<prefix>` | Saves the screen as BMP at each report |
| `RECOMP_TEX_DUMP=<prefix>` | Saves each texture as BMP |
| `RECOMP_RASTER_TEST` | Draws a magenta triangle to prove the renderer works |

## Threads

| Variable | What it does |
|---|---|
| `RECOMP_GUEST_LOCK=1` | Only one guest thread runs at a time. Good for race bugs |
| `RECOMP_GUEST_CPUS=<n>` | Pins the game to one core |
| `RECOMP_DISPATCH_GATE=1` | One-CPU gate; interrupts only at safe points |

## Input

| Variable | What it does |
|---|---|
| `RECOMP_KEYBOARD=1` | Keyboard acts as controller 1 |
