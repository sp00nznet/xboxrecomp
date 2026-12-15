# Contributing to xboxrecomp

Thanks for your interest in contributing to the Xbox static recompilation toolkit. This document covers what you need to get started, where to focus your efforts, and how to submit your work.

## Development Environment Setup

You need:

- **Windows 10/11** (the runtime targets Win32 APIs directly)
- **Visual Studio 2022** with the C/C++ workload (MSVC compiler required)
- **CMake 3.20+**
- **Python 3.10+** with `capstone` installed (`pip install capstone`)
- **Git**

Build the toolkit libraries:

```bash
git clone https://github.com/sp00nznet/xboxrecomp.git
cd xboxrecomp
cmake -S . -B build
cmake --build build --config Release
```

This produces six static libraries in `build/src/*/Release/`. See the [README](README.md) for the full architecture diagram and library descriptions.

### macOS

The toolkit and its tests build and run here too — the runtime's Win32 calls go
through the POSIX shims in `src/platform/`. One command sets everything up:

```bash
bash tools/macos/setup.sh
```

That creates a `.venv` with the Python dependencies and installs a `py` shell
function, so the `py -3` commands in these docs work as written — enough to run
`py -3 -m pytest tools/`. The conformance suite additionally needs container
images, which are large and slow to build, so they are opt-in:

```bash
bash tools/macos/setup.sh --test        # adds the images (~2.2 GB, ~10 min)
```

The Docker containers exist because conformance executes code as **real 32-bit x86** and
compares it against the lifted C. Apple Silicon has no such CPU — Rosetta
translates x86-64 only, and macOS dropped 32-bit support in Catalina — so a
`linux/386` container supplies one. What is substituted is the toolchain, never
the comparison. Two of the images carry MSVC under Wine, which the corpus and
XBE phases need because those exist to exercise MSVC's *own* codegen; see
[tools/conformance/msvc-wine/](tools/conformance/msvc-wine/).

After setup the suite runs exactly as it does on Windows, with the same commands.

## Project Structure

The repository has two halves:

1. **Python toolchain** (`tools/`) -- parses XBE files, disassembles x86, identifies library functions, and lifts machine code to C.
2. **C runtime libraries** (`src/`) -- six static libraries that replace Xbox hardware and kernel at link time.

See the [README](README.md) for the detailed directory tree and architecture diagram.

## Where Game Work Lives

> [!IMPORTANT]
> **Your game goes in its OWN repo. Never commit game work to xboxrecomp.**
> xboxrecomp stays game-agnostic. Generated C, game-only patches, notes: all live in your game repo.
> SDK fixes go to *your fork* of xboxrecomp, then back upstream as an opt-in pull request.

```
  sp00nznet/xboxrecomp  <-- pull request (opt-in, generic fixes only)
          ^
          |  fork
  YOU/xboxrecomp  (your fork)
          ^
          |  git submodule at xboxrecomp/
  YOU/my-game-recomp  (your game repo: template + generated code)
```

1. **Fork** xboxrecomp on GitHub (Fork button, top right).
2. **Create an empty repo** on GitHub for your game, e.g. `my-game-recomp`. Private is fine.
3. **Make the game project, linked to your fork.** Clone your fork once, then run the tool from it:

   ```bash
   git clone https://github.com/YOU/xboxrecomp.git
   cd xboxrecomp
   py -3 -m tools.new_game ../my-game-recomp --fork https://github.com/YOU/xboxrecomp.git
   ```

   This copies `templates/new-game/`, runs `git init`, and adds your fork as the `xboxrecomp/` submodule. The template's CMake builds against it automatically.

   Add `--xbe path/to/default.xbe` to also fill `src/main.c` (entry point, title name, paths) from the XBE. Add `--toml` for an [xboxrecomp-cli](https://github.com/apexJCL/xboxrecomp-cli) `game.toml` with the title ID and sha256 filled in.
4. **Push the game repo:**

   ```bash
   cd ../my-game-recomp
   git remote add origin https://github.com/YOU/my-game-recomp.git
   git add -A && git commit -m "init" && git push -u origin HEAD
   ```

5. **Fixed something in the SDK?** Do it inside `xboxrecomp/` (the submodule), on a branch:

   ```bash
   cd xboxrecomp
   git checkout -b fix/my-kernel-import
   # edit, test, commit
   git push -u origin fix/my-kernel-import      # goes to YOUR fork
   ```

   Open a pull request from that branch to `sp00nznet/xboxrecomp`, following [CONTRIBUTING.md](CONTRIBUTING.md). Then commit the new submodule pointer in your game repo, so the game builds against your fix today.

6. **Cloning your game repo on another PC?** Use `git clone --recursive`, or run `git submodule update --init` after a plain clone. Without it `xboxrecomp/` is empty and the build falls back to `../xboxrecomp`.
7. **Getting newer SDK changes:** click "Sync fork" on your fork's GitHub page, then in the game repo run `git submodule update --remote xboxrecomp` and commit the new pointer.

Rule of thumb: **if the change names a game, it stays in the game repo. If it helps every game, PR it.**

Full walkthrough: [docs/GAME_REPO_WORKFLOW.md](docs/GAME_REPO_WORKFLOW.md).

## How to Contribute

### Pick a Game and Run the Pipeline

The most valuable contribution is trying the toolkit on a new game. Follow the Quick Start in the README, and report what works and what breaks. Even partial results (e.g., "disassembly finds 2,000 functions but the lifter chokes on SSE2 code in function X") help improve the toolkit.

To get started with a new game project, copy the template from `templates/new-game/` into **its own repo** (see [Where Game Work Lives](#where-game-work-lives)) and customize it. See the template files for detailed comments. To also emit a `game.toml` for the optional [xboxrecomp-cli](https://github.com/apexJCL/xboxrecomp-cli) front end, run `py -3 -m tools.new_game DIR --toml` from this toolkit's root.

### Add New Kernel Imports

The Xbox kernel exports 366 functions. We currently implement 147 of them. Adding more is straightforward:

1. Find the kernel ordinal your game needs. The recompiler logs unresolved kernel calls at runtime (look for `[KERNEL] Unimplemented ordinal XXX` messages).
2. Look up the function signature on the [Xbox Dev Wiki kernel exports page](https://xboxdevwiki.net/Kernel).
3. Implement the function in the appropriate file under `src/kernel/`:
   - `kernel_memory.c` -- `MmAllocateContiguousMemory`, `MmMapIoSpace`, etc.
   - `kernel_file.c` -- `NtCreateFile`, `NtReadFile`, etc.
   - `kernel_thread.c` -- `PsCreateSystemThread`, `KeSetEvent`, etc.
   - `kernel_sync.c` -- mutexes, semaphores, critical sections
   - `kernel_rtl.c` -- RTL string and utility functions
   - `kernel_crypto.c` -- `XcSHAInit`, `XcRC4Crypt`, etc.
   - `kernel_hal.c` -- HAL functions (interrupts, DPC, timers)
   - `kernel_ob.c` -- object manager
   - `kernel_io.c` -- I/O manager
4. Register the function in `kernel_thunks.c` so the kernel bridge can dispatch to it.
5. Test by running a game that calls that ordinal.

Most kernel functions have direct Win32 equivalents. For example, `NtCreateFile` maps to `CreateFileA` with some path translation, and `KeWaitForSingleObject` maps to `WaitForSingleObject`.

### Improve the Lifter

The x86-to-C lifter lives in `tools/recomp/lifter.py`. It handles approximately 95% of x86 instructions. Areas that need work:

- **SSE/SSE2 instructions** -- many games use SIMD for math. The lifter needs patterns for `movaps`, `shufps`, `mulps`, packed operations, etc.
- **x87 FPU edge cases** -- `fprem`, `fsincos`, unusual stack manipulation patterns.
- **Segment prefix handling** -- Xbox uses `fs:` for TLS. The lifter needs to translate these to our TLS implementation.
- **Switch/jump table detection** -- indirect jumps through computed addresses (common in optimized switch statements).
- **LTCG artifacts** -- Link-Time Code Generation produces unusual calling conventions and cross-function register contracts.

When adding instruction support:
1. Add the translation pattern in `lifter.py`.
2. Test on a real game function that uses that instruction.
3. Verify the recompiled function produces the same behavior.

### Add New Runtime Features

The runtime libraries are where most per-game work happens. Key areas:

- **D3D8 render states** (`src/d3d/`) -- Xbox D3D8 has many states not yet translated to D3D11. Each game tends to hit different subsets.
- **Audio** (`src/audio/`, `src/apu/`) -- DirectSound buffer management, 3D audio positioning, ADPCM decoding.
- **NV2A GPU** (`src/nv2a/`) -- push buffer command parsing, texture formats, vertex shader microcode.
- **Input** (`src/input/`) -- rumble/vibration, multiple controllers, keyboard/mouse for debug builds.

### Document Xbox Formats

Every Xbox game has its own asset formats. If you reverse-engineer a texture format, audio container, or level file structure, document it. Open an issue or submit a PR with your findings.

## Code Style

- **C11** standard, targeting MSVC (Visual Studio 2022).
- **No external dependencies** for the runtime libraries. Everything needed is either in the Windows SDK or self-contained in this repo.
- Use `stdint.h` types (`uint32_t`, `int16_t`, etc.) rather than platform-specific types.
- 4-space indentation, no tabs.
- Function names: `xbox_ModuleName_FunctionName` for public APIs, `snake_case` for internal helpers.
- Comments: explain *why*, not *what*. The code should be readable on its own.
- Keep files focused. Each kernel source file covers one subsystem.

## Testing

The Python side of the toolchain has a test suite. Run it before opening a PR
(on macOS or Linux, run [setup](#macos-and-linux) once first):

```
py -3 -m pytest tools/       # unit tests
py -3 -m tools.conformance   # differential: lifted C vs the real CPU
```

The unit tests are fast and need no game files — the lifter tests assemble real byte
sequences and check the C that comes out. If you fix a lift, add the case.

`pytest tools/` reports **1 skipped**, and that is the expected result anywhere
without a 32-bit MSVC. The skip is `test_conformance.py`, which wraps the
differential suite: it needs an assembler and a CPU to compare against, and it
will not reach for the containers on its own, because building and running them
is far too heavy a side effect for a unit-test pass. That check is not going
unrun — `py -3 -m tools.conformance` is where it lives off Windows.

On a 64-bit Linux whose gcc can build 32-bit programs (`gcc-multilib` on
Debian and Ubuntu), the snippet phase and `tools.conformance.fuzz` need no
containers: the host runs the native side itself, when neither MSVC nor the
`xboxrecomp-gcc-i386` image is there. The corpus phase still needs MSVC and
says so when it skips.

To run it from pytest anyway, opt in explicitly:

```
XBOXRECOMP_PYTEST_DOCKER=1 py -3 -m pytest tools/
```

That needs the container images (`bash tools/macos/setup.sh --test`) and takes
longer. The unit tests are fast and need no game files — the lifter tests assemble real byte
sequences and check the C that comes out. If you fix a lift, add the case.

Running a game is still manual:

1. Build the runtime libraries.
2. Build a game project that uses them (Burnout 3, Wreckless, Blood Wake, or your own).
3. Run the recompiled game and verify it progresses further than before your change.
4. Check for regressions by running other games if your change touches shared code.

The VEH crash handler and ICALL trace ring buffer are your primary debugging tools. When a game crashes, the handler prints the faulting address, all Xbox register values, and recent indirect call targets.

## Where to ask

**[The sp00nznet recomp Discord](https://discord.gg/CRpzGWZFcu)** is the
community hub for these projects. Worth a look before starting something
substantial — it is the quickest way to find out whether someone is already on
it, or already stuck on it.

## Reporting Bugs and Submitting Findings

- **Bug reports**: Open a GitHub issue with the game name, the error output (crash log, ICALL failures), and the steps to reproduce.
- **Kernel gaps**: If a game needs an unimplemented kernel ordinal, file an issue with the ordinal number and which game needs it.
- **Lifter failures**: If the lifter produces incorrect C for a function, include the original disassembly and the generated C output.
- **Pull requests**: Fork the repo, make your changes on a branch, and open a PR. Describe what you changed and which game(s) you tested with.

## Credit

Contributors are listed in **[CONTRIBUTORS.md](CONTRIBUTORS.md)**, and that
includes people who only ever filed an issue. A good bug report is a
contribution — several of the entries there are exactly that. If you land
something and your name doesn't appear, that's our mistake: open a PR against
the file, or just say so on the issue.

## License

This project is licensed under the **MIT License**. By submitting a contribution, you agree that your work will be released under the same license.

The exception is the xemu-derived code under `src/apu/` and
`src/nv2a/nv2a_regs.h`, which is LGPL-2.1-or-later and stays that way — see
[NOTICE](NOTICE). If you patch those files, your change is LGPL too, and the
existing copyright headers must stay intact.

### Where your code comes from

Contributions must be your own work, or come from a source whose licence is
compatible with MIT (MIT, BSD, zlib, Apache-2.0, public domain). Specifically:

- **Don't port code from GPL projects** -- Cxbx-Reloaded, the GPL parts of
  xemu, MAME's GPL drivers, or other Xbox recompilation projects under the GPL.
  Rewriting it line by line doesn't change that. Reading one to understand how
  the hardware behaves is fine; carrying its code or structure across is not.
  A fix you saw in another project is best submitted as a description of the
  bug, and we'll write it fresh.
- **If something came from elsewhere, say so in the PR**, with a link, and
  keep any copyright header. A licence problem found at review costs a
  comment; one found after release means untangling history.
- The same applies to AI-assisted code: if it looks like it reproduces an
  existing project, check where it came from before submitting it.
