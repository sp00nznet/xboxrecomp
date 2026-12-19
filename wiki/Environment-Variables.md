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

## Let the toolkit pick them

You don't have to guess. Two tools do it for you.

| Step | What to do |
|---|---|
| 1 | Keep the game's switches in **`recomp.env`** ([PR #441](https://github.com/sp00nznet/xboxrecomp/pull/441), not merged yet) in your game project folder: one `KEY=VALUE` per line. The exe reads it at start (a copy beside the `.exe` wins). `tools.new_game` makes one with every switch commented out |
| 2 | From the project folder, run `py -3 -m tools.env_probe build\Release\my_game.exe --lock`. It tries the switches one by one (30 s each), keeps what gets the game further, and writes them into `recomp.env` |
| 3 | Rebuild or re-run: the same switches apply every time, no shell setup |
| 4 | Look at `best_frame.bmp` in the probe's log folder: the last frame of the best run. Is it the title screen? |

Long intro (minutes of movies)? Give each run more time: add `--secs 300`. Menu shows only after minutes of loading? Add `--final-secs 300` (the last run, which makes `best_frame.bmp`, is 150 s by default).

**Which switches go together?** See the recipes on [[What 17 Games Taught Us]]: symptom → switches, from 17 real games.

**Black window, no frames?** This set took two retail games from a black window to their intro (2,000+ frames in 25 s):

`RECOMP_PB_EXEC=1` + `RECOMP_D3D_DEVICE=<va>` ([PR #442](https://github.com/sp00nznet/xboxrecomp/pull/442), not merged yet) + `RECOMP_AC97_READY=1`

Get `<va>` with `py -3 -m tools.d3d_wait game\default.xbe`. `env_probe` finds the address and tries it for you.

**Stuck on a black screen during the intro movie?** Add `RECOMP_SKIP_MOVIES=1` ([PR #432](https://github.com/sp00nznet/xboxrecomp/pull/432), not merged yet). Two test games went from there to their title screen (Press START, main menu).

## First run

| Variable | What it does |
|---|---|
| `RECOMP_FB_WINDOW=1` | Opens a window showing the frame buffer. **Off by default: no window without it.** On Windows *any* value turns it on, even `0`. To turn it off, remove it |
| `RECOMP_WATCHDOG_SECS=10` | Good starting value while bringing a game up (see below) |

## Finding why it's stuck

| Variable | What it does |
|---|---|
| `RECOMP_WATCHDOG_SECS=N` | Dumps registers + guest stack if no progress for N seconds. Names the wait |
| `RECOMP_WAIT_LOG=1` | Logs every wait that timed out or took 500 ms+. With `RECOMP_WATCHDOG_SECS` it also lists threads **still** stuck in a wait (`[WAIT] still blocked`) ([PR #433](https://github.com/sp00nznet/xboxrecomp/pull/433), not merged yet) |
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
| `RECOMP_DVD_STRUCTURE=1` ([PR #427](https://github.com/sp00nznet/xboxrecomp/pull/427), not merged yet) | Answers the disc checks a real drive answers. Fixes games that reboot at 0 s (`[EXIT] HalReturnToFirmware routine=2`) |
| `RECOMP_ASYNC_IO=1` | Reports a disc read as still in progress, as a real drive does. Fixes games that show "There's a problem with the disc you're using" |
| `RECOMP_IO_APC_DEFER=1` ([PR #431](https://github.com/sp00nznet/xboxrecomp/pull/431), not merged yet) | Runs a read's "done" callback at the game's next wait, as a real Xbox does, not inside the read. Fixes loading or a movie that stops right after a file read |
| `RECOMP_SKIP_MOVIES=1` | Tells the game its movie files (`.xmv` `.bik` `.sfd` `.wmv`) are missing, so it skips them. Fixes a black screen during an intro movie. For bring-up only: you lose the movies. Leave it off if the game's menu is itself a movie |
| `RECOMP_HEAP_RECLAIM=1` | Reuses memory the game freed. Fixes a title screen that stays black because a big allocation (the title art) was refused |
| `RECOMP_CMDLINE=<text>` | Passes a command line to the game |
| `RECOMP_SAVE_DIR=<dir>` | Where saves go (absolute path) |
| `RECOMP_EXT_VMA=1` | Lets the game use memory above the normal RAM mirrors. If every file open then fails (`[FILE] ?`), update your SDK: older toolkits refused to read those names ([PR #435](https://github.com/sp00nznet/xboxrecomp/pull/435), not merged yet) |

## Graphics

| Variable | What it does |
|---|---|
| `RECOMP_PB_EXEC=1` | Runs the game's GPU pushbuffer (for titles with static XDK D3D) |
| `RECOMP_D3D_DEVICE=<va>` | Answers D3D's "wait for the GPU" loop. Fixes a black window with 0 frames. `<va>` comes from `py -3 -m tools.d3d_wait game\default.xbe`. Game has its own D3D and `d3d_wait` finds nothing? Use `<va>:<put>:<get>` with the two offsets its spin loop compares |
| `RECOMP_D3D_CAUGHT_UP=1` | With `RECOMP_D3D_DEVICE` + `RECOMP_PB_EXEC`: the GPU always reads as finished. Try it if the set above still shows nothing |
| `RECOMP_NV2A_TRACE` | Shows whether the GPU queue moves at all |
| `RECOMP_PGRAPH_TRAP=1` | Needed for D3D8 3925 flips (Windows) |
| `RECOMP_VBLANK[=paced]` | Raises vblank interrupts |
| `RECOMP_PB_WALK=dma` | Walks the pushbuffer as the GPU's DMA engine does, so D3D's "signal me" interrupt arrives. Part of the LOADING-screen set (with `RECOMP_TITLE_KEVENTS`, `RECOMP_PGRAPH_TRAP`, `RECOMP_VBLANK`, `RECOMP_IO_APC_DEFER`) |
| `RECOMP_FLIP_PACING[=edge]` | Holds each flip to the vblank count, so the game doesn't run too fast |
| `RECOMP_FB_DUMP=<prefix>` | Saves the screen as BMP at each report |
| `RECOMP_TEX_DUMP=<prefix>` | Saves each texture as BMP |
| `RECOMP_RASTER_TEST` | Draws a magenta triangle to prove the renderer works |

## Threads

| Variable | What it does |
|---|---|
| `RECOMP_GUEST_LOCK=1` | Only one guest thread runs at a time. Good for race bugs |
| `RECOMP_GUEST_CPUS=<n>` | Pins the game to one core |
| `RECOMP_DISPATCH_GATE=1` | One-CPU gate; interrupts only at safe points. Helped about half of our test games |
| `RECOMP_TITLE_KEVENTS=1` | Makes events the game builds by hand (not through the kernel) work as real events. Part of the LOADING-screen set |

## Input

| Variable | What it does |
|---|---|
| `RECOMP_HID=<profiles>` ([PR #439](https://github.com/sp00nznet/xboxrecomp/pull/439), not merged yet) | Windows. Reads controllers XInput cannot see. A list of profiles, each off until you name it: `generic` (or `1`) for plain USB gamepads, `triton` for the Steam Controller 2026 (codename Triton) without Steam Input, `all` for every profile, `auto` for more than one pad: it finds known controllers, also one switched on mid-game, and the pad you used last drives the game (add `generic` for plain USB gamepads). Example: `RECOMP_HID=generic,triton`, or `RECOMP_HID=auto` |
| `RECOMP_KEYBOARD=1` | Keyboard acts as controller 1 |
