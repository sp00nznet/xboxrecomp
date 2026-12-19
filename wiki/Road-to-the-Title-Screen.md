# Road to the Title Screen

> **Level:** Intermediate · **Read:** 5 min · New words? See the [[Glossary]].

**Bring-up goes in stages. Finish one before starting the next.** This page says what each stage needs and how you know you're done.

## Stage 0 — It builds

- [ ] Pipeline steps 1–7 done ([[Getting Started]])
- [ ] `main.c` has your entry point, XBE path and game folder
- [ ] Game repo builds a `.exe`

**Done when:** you have an `.exe` and it starts.

## Stage 1 — Past the entry point

The CRT runs `_mainCRTStartup`, then `main()`.

- Needs: memory layout, kernel thunk table, dispatch table
- Usual blockers: missing thread start routine, swallowed functions, missing kernel ordinals
- Tools: `tools/seed_from_log`, `[KERNEL]` log lines

**Done when:** the game's own `main` runs and makes kernel calls past the first few.

## Stage 2 — Hardware init

The game creates its D3D device, DirectSound and input.

- Needs: working kernel + D3D, an audio answer it accepts
- Usual blockers: GPU spin-waits, audio probe failing (game skips whole init)
- Tools: `RECOMP_WATCHDOG_SECS`, `RECOMP_AC97_READY=1`, `RECOMP_WAIT_LOG=1`

**Done when:** no hangs; threads run; vblank and DPCs fire.

## Stage 3 — Asset loading

Textures, models and levels come off the "disc".

- Needs: file I/O, path translation, full extracted game data
- Usual blockers: missing files, wrong working folder, `.rdata` string corruption
- Tools: `RECOMP_MISSING_FILES=all`

**Done when:** the missing-files report is empty (or only optional files).

## Stage 4 — First frame

- Needs: rendering. Either the D3D8 → D3D11/GL layer, or the pushbuffer executor for titles that link XDK D3D statically
- Usual blockers: "runs, never draws a frame", `Present` never returning
- Tools: `RECOMP_PB_EXEC=1`, `RECOMP_NV2A_TRACE=1`, `RECOMP_PGRAPH_TRAP=1`, `RECOMP_FB_DUMP=<prefix>`, `RECOMP_RASTER_TEST`

**Done when:** something the game drew is on screen.

## Stage 5 — Title screen / menus

- Needs: input, more render states, often movies (XMV/Sofdec)
- Usual blockers: first movie crashing (library sections with no functions), missing render states
- Tools: [[Debugging]], [[Common Issues]]

**Done when:** you can see and move through the menu.

## After that

Audio, saves (`RECOMP_SAVE_DIR`), gameplay, performance, then mods (widescreen, HD). The generated C is yours to change.

## Keep a log

Write down every fix: symptom → cause → fix → what changed. After a while 80% of crashes come from 5–6 causes, and you fix new ones in minutes.

Every manual step you repeat is a candidate for an SDK tool. Open an issue or PR for it.

## 17 games, side by side

To test the toolkit, we ran the same automated steps on 17 retail games, one game per run: 10 reached a title screen or menu. The switch recipes, timings and open puzzles are on [[What 17 Games Taught Us]].

## A real run, stage by stage

One game went from `default.xbe` to its title screen in a day. Each problem below is generic: it can hit any game. Only the addresses differ.

| Stage | What went wrong | Fix |
|---|---|---|
| 0 · Builds | Hundreds of calls left as empty stubs after lifting | Disasm ran with `--text-only`. Re-run without it, so the XDK sections (`D3D`, `DSOUND`, …) get lifted too |
| 0 · Builds | Build used one CPU core | Add `/MP` next to `/bigobj` |
| 0 · Builds | One generated file took hours to compile | Lift with `--split-functions 1000`. If one file is still slow, build just that file at `/Od` |
| 0 · Builds | `recomp_manual.c` can't find `recomp_types.h` | Put `src/recomp/gen` on the include path. Include `recomp_types.h`; don't write your own `extern`s |
| 2 · Hardware init | Froze after 0.2 s. Watchdog `esp` stuck, return addresses in `D3D`, a register holds `0x8000xxxx` | D3D's "wait for the GPU to catch up" loop. Use the documented fix in [D3D8LTCG device context](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/technical/d3d8ltcg-device-context.md#the-same-loop-in-other-titles): only two addresses (the device pointer and the wait function) differ per game |
| 3 · Assets | Hundreds of failed file opens | Optional files (icons, override archives). The game kept going. See [False alarms](Common-Issues#8-false-alarms-looks-broken-isnt) |
| 4 · First frame | Needed to see the first frame | `RECOMP_PB_EXEC=1` plus `RECOMP_FB_DUMP=<prefix>`. The title screen showed in the dumps |

Sources: [GETTING_STARTED Step 9](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/GETTING_STARTED.md#step-9-get-to-menus), [lessons-learned.md](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/technical/lessons-learned.md).
