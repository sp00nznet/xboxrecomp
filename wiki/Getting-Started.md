# Getting Started

> **Level:** Beginner · **Read:** 8 min (running it takes longer) · New words? See the [[Glossary]].

**Goal: turn your `default.xbe` into a `.exe` you can run.** Expect it to crash the first time. That is normal.

Long version, with the *why* behind every flag: [docs/GETTING_STARTED.md](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/GETTING_STARTED.md).

## What you need

The Python steps run anywhere. The OS only matters for building and running the game:

| | Build with | Graphics | Notes |
|---|---|---|---|
| **Windows 10/11** | Visual Studio 2022 (MSVC) | D3D11 | Most complete. Start here if you can |
| **Linux** | GCC / Clang | OpenGL 3.3 | Run `bash tools/linux/install_deps.sh` |
| **macOS** | Clang | OpenGL 3.3 | Run `bash tools/macos/setup.sh` |

Also:
- **Python 3.10+** and `py -3 -m pip install capstone` (plain `pip` may install into a different Python)
- **CMake 3.20+**, Git
- A game disc image **you own**

`py -3` is the Windows Python launcher. On Linux/macOS use `python3`.

## Before you start

New? Do [[Set Up Your PC]] and [[Your First Run]] first. Not sure your PC is ready? Run `py -3 -m tools.setup_check` ([[Check Your PC]]; [PR #428](https://github.com/sp00nznet/xboxrecomp/pull/428), not merged yet).

Then set up your game repo: [[Game Repo Workflow]]. The examples below call it `../mygame`.

## The steps

Run 1–6 from the xboxrecomp folder.

1. **Get the XBE.** Extract `default.xbe` and the game data from your disc image (`extract-xiso` or `xdvdfs`). Put them in `game_files/`. See [disc-image.md](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/formats/disc-image.md).
2. **Parse it.** `--json` is required; the next step reads it.
   ```
   py -3 -m tools.xbe_parser game_files/default.xbe --json game_files/default_analysis.json
   ```
3. **Find functions.**
   ```
   py -3 -m tools.disasm game_files/default.xbe -v
   ```
   **Don't add `--text-only`.** The game's own D3D and audio code lives in XDK sections and must be lifted too. In one real game, `--text-only` left 343 calls as empty stubs.
4. **Label library functions.**
   ```
   py -3 -m tools.func_id game_files/default.xbe -v
   ```
5. **Recover calling conventions.** Skip it and every signature is a guess.
   ```
   py -3 -m tools.abi_analysis game_files/default.xbe -v
   ```
6. **Optional: real names with Ghidra.** Do this before step 7. See [ghidra_naming](https://github.com/sp00nznet/xboxrecomp/blob/main/tools/ghidra_naming/README.md).
7. **Lift to C.** Writes the code straight into your game repo.
   ```
   py -3 -m tools.recomp game_files/default.xbe --all --split 250 --split-functions 1000 --gen-dir ../mygame/src/recomp/gen
   ```
   **Keep `--split-functions 1000`.** It cuts huge functions into chunks. Without it, one file can take hours to compile. See [function splitting](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/technical/function-splitting.md).
8. **Fill in `main.c`.** In `../mygame/src/main.c`, set the three constants from step 2's output:
   ```c
   #define YOUR_GAME_ENTRY_POINT   0x001D2807          /* XBE entry point VA */
   #define YOUR_GAME_XBE_PATH      "game/default.xbe"
   #define YOUR_GAME_DIR           "game"
   ```
   Then copy `default.xbe` and the game data to where `YOUR_GAME_DIR` points. These paths are relative to the **folder you run the `.exe` from**, not the `.exe` itself.
9. **Build** from the game repo, not from xboxrecomp:
   ```
   cd ../mygame
   cmake -S . -B build
   cmake --build build --config Release
   ```
10. **Run it, watch it crash.** Use the [first run command](Common-Issues#first-run-command) so you get a window and a log. Then go to [[Common Issues]] and [[Road to the Title Screen]].

## What to expect

1. **Boot** — get past the entry point
2. **Stub** — skip hardware you have not built yet
3. **Fix ICALLs** — indirect calls; the hardest 10%
4. **Add runtime** — kernel, D3D, input, as the game asks
5. **Iterate** — every crash teaches you something

Burnout 3 took about two weeks from empty repo to 3D tracks on screen.

## Optional front end: xboxrecomp-cli

Use [xboxrecomp-cli](https://github.com/apexJCL/xboxrecomp-cli) (`xbr`) for your `game.toml`. It wraps this whole pipeline with pinned tools, cross-builds and packaging. See [[xboxrecomp CLI]].
