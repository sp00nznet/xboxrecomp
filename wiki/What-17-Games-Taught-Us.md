# What 17 Games Taught Us

> **Level:** Beginner to Intermediate · **Read:** 10 min · New words? See the [[Glossary]].

**We took 17 retail Xbox games from a fresh `default.xbe` towards their title screen, using only the toolkit.** 11 reached a title screen or menu. This page is what we learned, so your first game goes faster.

Games are named only as examples. Every fix below is generic: it can hit any game, and every switch is off unless you turn it on.

## The short version

1. **Let the tools do the first boot.** They build, try switches and add missed functions for your one game; repeat until nothing improves (see [How we ran each game](#how-we-ran-each-game)). Most of our games needed no hand code at all.
2. **Most games need the same 3 switches.** `RECOMP_PB_EXEC=1` + `RECOMP_D3D_DEVICE=<va>` ([PR #442](https://github.com/sp00nznet/xboxrecomp/pull/442), not merged yet) + `RECOMP_AC97_READY=1`. `env_probe` ([PR #441](https://github.com/sp00nznet/xboxrecomp/pull/441), not merged yet) finds the address and tries them for you.
3. **Give it time.** Builds take 10–25 min. Some games show their menu after 45 s, one after 150 s. A black window at 30 s is not a failure yet.
4. **Look at the picture, not the log.** `env_probe` saves `best_frame.bmp`. It tells you in one second whether you hit the title screen.
5. **A switch that "does nothing" alone may be half of a pair.** Some fixes only work together. `env_probe` tries those as one bundle.

## The results

| Result | Count | Examples |
|---|---|---|
| Title screen or menu | 11 | Backyard Wrestling 1 and 2, 50 Cent: Bulletproof, Constantine, Fallout: Brotherhood of Steel, Van Helsing, Marvel Nemesis, Red Dead Revolver, Wreckless, True Crime: NYC, X-Men Legends |
| Stuck before a useful picture | 6 | Burnout 3, Halo, Hulk, 3 Lord of the Rings games |

Two games (Wreckless, Van Helsing) were proven again from a clean SDK checkout and a brand-new project, with no hand edits.

## How we ran each game

One game per run: the toolkit works on one game at a time. Run these steps once for your game; you can copy this. (To test the toolkit we ran them on all 17 with a script of our own. That script is a test tool, not part of the toolkit.)

| Step | What happens | Tool |
|---|---|---|
| 1 | Make a game project from the template | `tools.new_game` (see [[Game Repo Workflow]]) |
| 2 | Lift the XBE to C | pipeline steps 1–5 (see [[Getting Started]]) |
| 3 | Build. A file that stalls the compiler is rebuilt at `/Od` by itself | `tools.build_watch` ([PR #429](https://github.com/sp00nznet/xboxrecomp/pull/429), not merged yet) |
| 4 | Try the runtime switches, keep what helps, write them to `recomp.env` | `tools.env_probe --lock` |
| 5 | Add functions the game called but disasm missed, then go back to step 2 | `tools.seed_from_log` |


## Recipes: symptom → switches

These combos came up again and again. Put them in your game's `recomp.env`. Each row links to the full fix.

| What you see | Try | Details |
|---|---|---|
| Black window, 0 frames | `RECOMP_PB_EXEC=1` + `RECOMP_D3D_DEVICE=<va>` + `RECOMP_AC97_READY=1` | [D3D wait](Common-Issues#5-hangs-and-black-screens) |
| Crash in `DSOUND` right after the black window is fixed | add `RECOMP_AC97_READY=1` | [Hangs table](Common-Issues#5-hangs-and-black-screens) |
| Game reboots at 0 s (`HalReturnToFirmware`) | `RECOMP_DVD_STRUCTURE=1` ([PR #427](https://github.com/sp00nznet/xboxrecomp/pull/427), not merged yet) | [Environment Variables](Environment-Variables#getting-past-boot) |
| "Problem with the disc" screen | `RECOMP_ASYNC_IO=1` | [Environment Variables](Environment-Variables#getting-past-boot) |
| Black screen during an intro movie | `RECOMP_SKIP_MOVIES=1` ([PR #432](https://github.com/sp00nznet/xboxrecomp/pull/432), not merged yet) (leave off if the menu itself is a movie) | [Hangs table](Common-Issues#5-hangs-and-black-screens) |
| LOADING screen that never ends | all five together: `RECOMP_PB_WALK=dma`, `RECOMP_TITLE_KEVENTS=1`, `RECOMP_PGRAPH_TRAP=1`, `RECOMP_VBLANK=1`, `RECOMP_IO_APC_DEFER=1` ([PR #431](https://github.com/sp00nznet/xboxrecomp/pull/431), not merged yet) | [Hangs table](Common-Issues#5-hangs-and-black-screens) |
| Loading stops right after a file read | `RECOMP_IO_APC_DEFER=1` | [Hangs table](Common-Issues#5-hangs-and-black-screens) |
| Title screen stays black, game still drawing | `RECOMP_HEAP_RECLAIM=1` | [Hangs table](Common-Issues#5-hangs-and-black-screens) |
| Game has its own D3D; `d3d_wait` finds nothing | `RECOMP_D3D_DEVICE=<va>:<put>:<get>` | [Environment Variables](Environment-Variables#graphics) |
| Every file open fails, log shows `[FILE] ?` | update your SDK (fixed for `RECOMP_EXT_VMA` titles in [PR #435](https://github.com/sp00nznet/xboxrecomp/pull/435), not merged yet) | [Common Issues](Common-Issues#4-first-run-boot) |

How often each came up, in the 10 games that reached a title screen:

- **The trio** (PB_EXEC + D3D_DEVICE + AC97_READY): almost every game.
- **DISPATCH_GATE**: about half. A one-CPU gate that stops some timing races.
- **SKIP_MOVIES**: 4 games stuck in an intro movie.
- **DVD_STRUCTURE**: games with a disc check.
- **Seeding missed functions**: every game, 2–7 functions each.

## Lessons, one by one

### 1. One file always stalls the compiler

Every game had 1–2 generated files that MSVC chewed on for hours, or that used 10+ GB of memory. `tools.build_watch` spots them (over 10 min, or over 6 GB) and rebuilds just those at `/Od`. It writes them to `slow_chunks.txt`, so the next build is fast too.

- First build: 11–26 min. Later builds: 1–9 min.
- See [Common Issues: Build](Common-Issues#3-build).

### 2. "No frames" is nearly always the GPU wait

A game that runs but never draws is usually stuck in D3D's "wait for the GPU" loop. Nothing consumes its command buffer, so it waits for ever.

- `tools.d3d_wait` reads the device address from the XBE. No disassembler needed.
- Some games keep the two fields 4 bytes later. `d3d_wait` spots that and prints the offset form for you.
- A game can have more than one global that waits like the device. The busiest is not always the right one. `d3d_wait` puts first the one whose code sends the GPU's semaphore-release command, which is the real device.

### 3. Fix one thing, the next thing shows

Past the GPU wait, games start DirectSound. With no audio chip answer, it crashes. That is why `RECOMP_AC97_READY=1` belongs in the trio.

`env_probe` handles this: when a switch crashes *after getting further*, it tries the others on top of it.

### 4. Some switches only work as a team

The never-ending LOADING screen needed **five** switches at once. Any one alone did nothing, or hung. If you test switches one by one by hand, you will never find this. `env_probe` tries known bundles as one candidate.

### 5. Movies are the most common late wall

The movie player waits for frames the toolkit can't show yet. `RECOMP_SKIP_MOVIES=1` tells the game its movie files are missing; most games just skip them.

- Fallout's main menu **is** a movie. Skipping movies there hides the menu. Check `best_frame.bmp`.

### 6. Slow is not stuck

- Van Helsing's menu shows at ~45 s.
- True Crime sat on a copyright splash at ~2 fps, then showed Press START at ~150 s.

`env_probe` now does one final 150 s run with every pick to make `best_frame.bmp`. For a game that loads for minutes, add `--final-secs 300`. For a long intro, give each test run more time with `--secs 300`.

### 7. Score more than frames

Frame count alone lies. A game can flip 3,000 black frames. `env_probe` ranks runs by: time alive, then files opened, then how much of the last frame is lit, then frames, then threads.

### 8. Failed file opens are often fine

Games probe for optional files in several folders. One game had about 290 misses and still reached its title screen. Worry only if the game stops right after a miss. See [False alarms](Common-Issues#8-false-alarms-looks-broken-isnt).

### 9. Find the wait that never returns

`RECOMP_WAIT_LOG=1` with `RECOMP_WATCHDOG_SECS=10` lists every thread **still** blocked, with its handle ([PR #433](https://github.com/sp00nznet/xboxrecomp/pull/433), not merged yet). That turned "it's frozen" into "it waits on this event" in minutes. See [[Debugging]].

### 10. Write the fix once, for every game

Every gap we hit became a generic switch or tool, with a test, and no game's addresses in the SDK. The per-game part is one line in that game's `recomp.env`. Do the same when you send a fix back: see [[Contributing]].

## Still unsolved (good first puzzles)

Want to help? These are open. Each is a symptom any game might show.

| Symptom | What we know so far |
|---|---|
| Menu shows, but its button labels are not drawn | Text drawing; not traced yet |
| Black after the intro movie, game still running | The renderer skips many GPU command kinds this game uses |
| Spins on a GPU flush with a zeroed device pointer | D3D's device pointer is 0 when the wait starts |
| Loader waits on an event nothing sets | No switch moves it yet |
| LOADING animation for ever after the last movie | Main thread loops; only an idle worker is blocked |
| Crash at start: a worker calls through a queue slot holding -1 | Either memory that should start as zero, or a missed function that fills the queue |
| Loading bar stops | A music stream is opened but never serviced |

Found a fix? See [[Contributing]], or say so on [Discord](https://discord.gg/CRpzGWZFcu).

## Read next

- [[Road to the Title Screen]]: the stages, and how to know each is done
- [[Common Issues]]: every symptom and fix in one place
- [[Environment Variables]]: what each switch does
