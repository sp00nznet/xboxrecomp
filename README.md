# xboxrecomp

```
 #   #  ####    ###   #   #         #####   ###    ###   #       ###
 #   #  #   #  #   #  #   #           #    #   #  #   #  #      #
  # #   ####   #   #   # #            #    #   #  #   #  #       ##
  # #   #   #  #   #   # #            #    #   #  #   #  #         #
 #   #  #   #  #   #  #   #           #    #   #  #   #  #         #
 #   #  ####    ###   #   #           #     ###    ###   #####   ###

 Static Recompilation Toolkit for Original Xbox Games
```

> Turn any Xbox game binary into a native executable for Windows, Linux or macOS. No emulation. No interpreter. Just raw, recompiled C.

**[Join the sp00nznet recomp Discord](https://discord.gg/CRpzGWZFcu)** — the
community hub for sp00nznet's recomp projects, where ps3recomp development
happens in the open. Good place to ask questions, show a port you are working
on, or find out what people are stuck on before you duplicate the effort.

**Title-agnostic.** The runtime, kernel layer, D3D8 abstraction, NV2A translator, and the Python pipeline (parser → disasm → func_id → abi_analysis → recomp) all derive per-title layout and behavior from the XBE itself. *Burnout 3: Takedown* was the reference title the toolkit was built against, so many docs use its metrics as examples — see `docs/technical/candidate-games.md` for ports in progress.

### Recent Changes

**Current version: v0.19.0 — _"Out of Turn"_ (December 2026).**
See the [Changelog](#changelog) for what landed and when.

---

## What Is This?

This is a complete toolkit for **statically recompiling original Xbox (2001-2005) games** from their retail XBE executables into native programs: Windows first, with Linux and macOS (x86-64 and arm64) hosts too.

Static recompilation takes the raw x86 machine code from an Xbox binary and translates every function — every `mov`, every `jmp`, every `call` — into equivalent C source code. That C code compiles with MSVC into a native x86-64 `.exe` that runs on modern Windows; the runtime libraries also build on Linux and macOS, x86-64 or arm64, with SDL3 and OpenGL standing in for Win32 and D3D11. The game's original logic executes directly on your CPU, not through an interpreter or JIT compiler.

**This is the first *public* static recompilation toolkit for the original Xbox.**
Microsoft got here first: their internal Ficl/Fission recompiler shipped Xbox
back-compat on the 360. We have since studied it — see
[Microsoft's Own Recompiler](docs/technical/ms-fusion-recompiler.md).

The technique has been proven on other platforms — [N64Recomp](https://github.com/N64Recomp/N64Recomp) showed MIPS-to-C was viable, [XenonRecomp](https://github.com/hedge-dev/XenonRecomp) brought it to Xbox 360's PowerPC — but nobody had tackled the OG Xbox until now. Its x86 architecture makes it both easier (same instruction set family as the host) and harder (variable-length instructions, complex addressing modes, x87 FPU stack) than MIPS or PPC targets.

### Why Not Just Use an Emulator?

Emulators are great. Cxbx-Reloaded and xemu do incredible work. But static recomp offers some unique advantages:

- **Native performance** — recompiled code runs at full speed, no interpretation overhead
- **Moddability** — the output is human-readable C code; you can patch, extend, and improve the game
- **Portability** — the C output can target any platform with a C compiler (ARM, RISC-V, WebAssembly...)
- **Preservation** — a self-contained native binary is the ultimate form of game preservation
- **Understanding** — the process forces you to deeply understand the game at the machine code level

## The Pipeline

```
         YOUR XBOX DISC
              |
              v
    +-------------------+
    |  1. Extract XBE   |     Extract default.xbe from the disc image
    +-------------------+
              |
              v
    +-------------------+
    |  2. Parse XBE     |     Read headers, sections, kernel imports
    +-------------------+     tools/xbe_parser/
              |
              v
    +-------------------+
    |  3. Disassemble   |     Find functions, build control flow graphs
    +-------------------+     tools/disasm/
              |
              v
    +-------------------+
    |  4. Identify      |     Classify: CRT, RenderWare, D3D, game code
    +-------------------+     tools/func_id/
              |
              v
    +-------------------+
    |  5. Lift to C     |     Translate x86 instructions to C statements
    +-------------------+     tools/recomp/
              |
              v
    +-------------------+
    |  6. Build Runtime  |    Kernel shim, D3D translation, memory layout
    +-------------------+     templates/runtime/
              |
              v
    +-------------------+
    |  7. Compile & Run  |    MSVC builds native .exe — game runs!
    +-------------------+
```

## Runtime Libraries

Following the [RexGlueSDK](https://github.com/rexglue/rexglue-sdk) pattern (which does the same for Xbox 360 via Xenia), xboxrecomp provides link-time libraries extracted from [xemu](https://github.com/xemu-project/xemu) and purpose-built compatibility layers. Your recompiled game links against these — no emulator needed at runtime.

| Library | Source | What It Does |
|---------|--------|-------------|
| **xbox_kernel** | Custom | Xbox kernel → Win32 (all 371 ordinals routed: 347 `bridge_*` functions + 24 data exports — memory, file I/O, threading, sync, crypto, HAL, EEPROM, SMBus), plus the NV2A pushbuffer executor for titles that statically link the XDK's D3D |
| **xbox_d3d8** | Custom | D3D8 → D3D11 graphics: **4-stage multi-texture** FFP pipeline, **NV2A register combiner** pixel shaders, **programmable vertex shaders** (NV2A microcode → HLSL), **hardware T&L lighting** (8 lights), **vertex fog**, DrawPrimitiveUP ring buffer, texture unswizzling, 20+ format conversions. On Linux/macOS a separate OpenGL 3.3 back end (SDL3 + libepoxy, `d3d8_gl.c`) |
| **xbox_dsound** | Custom | DirectSound → software mixer (IDirectSound8/IDirectSoundBuffer8) |
| **xbox_apu** | xemu *(LGPL-2.1+)* | MCPX APU audio (256-voice processor, ADPCM/PCM, envelopes, HRTF). On by default (`RECOMP_AC97_READY`) on x86-64 Windows/Proton (XAudio2) and on macOS/Linux arm64 (SDL3, A64 MMIO decoder); off on x86-64 POSIX. The GP DSP doorbell ack is derived by default (`RECOMP_APU_DSP_ACK=auto`; an explicit address, or `0`/`off`, still overrides). The GP and EP run the title's DSP programs on the [dsp56300](https://github.com/xemu-project/dsp56300) JIT by default, on every target with a prebuilt archive (`XBOXRECOMP_APU_DSP`; `RECOMP_APU_DSP=0` picks the stub) |
| **xbox_nv2a** | xemu *(regs, LGPL-2.1+)* + Custom | NV2A GPU (register handlers, MMIO interception, push buffer parsing, PGRAPH → D3D11 translation) |
| **NV2A pushbuffer executor** *(in xbox_kernel)* | Custom | One pushbuffer walker (`nv2a_pb_scan.c`) behind a backend seam (`nv2a_pb_state.h`): a CPU rasteriser on every host (vertex programs, combiners, bilinear, threaded rows), **D3D11** on Windows and **Metal** on macOS. With `-DXBOXRECOMP_DXVK_NATIVE=ON` (default OFF) Linux runs the same D3D11 backend on Vulkan, through the pinned [dxvk-native](https://github.com/doitsujin/dxvk) 3.1.1 steamrt-sniper release and HLSL compiled by [vkd3d-shader](https://gitlab.winehq.org/wine/vkd3d) 2.1 *(LGPL-2.1+, built unmodified by `tools/linux/vkd3d.sh`; pins in `cmake/dxvk_native.cmake` and `cmake/vkd3d_shader.cmake`)*; `RECOMP_PB_BACKEND` then defaults to `d3d11`. Vertex microcode and the combiners each have one decoder (`nv2a_vsh_fields.h`, `nv2a_combiner.h`) shared by the CPU path and both shader generators (HLSL, MSL) |
| **xbox_input** | Custom | Xbox gamepad → XInput, plus the keyboard as the port-0 pad (`RECOMP_KEYBOARD=1`) with one key map on every host |
| **xbox_usb** | Custom | MCPX OHCI host controllers, so a title's statically linked XAPI finds a pad |
| **xbox_video** | Custom | FMV playback: Media Foundation decode onto a D3D8 texture, plus a window on the guest framebuffer. For titles whose video is a container Windows already decodes, the emulated decoder does not have to work for the video to be watchable — and the title still decides when it plays |

### Building the Libraries

```bash
cd xboxrecomp
cmake -S . -B build
cmake --build build --config Release
```

This produces the static libraries in the table above, plus the `platform` layer they share, in `build/src/*/Release/` (`build/src/*/` with a single-config generator). Link your game project against `xboxrecomp` (umbrella target) or individual libraries.

On POSIX, a project that uses the NV2A pushbuffer executor directly can omit
the bundled OpenGL D3D8 layer and its libepoxy dependency:

```bash
cmake -S . -B build -DXBOXRECOMP_BUILD_D3D8=OFF
```

When embedding xboxrecomp with `add_subdirectory`, a parent may instead define
its own `xbox_d3d8` target before adding the toolkit. The default remains the
bundled D3D11 implementation on Windows and OpenGL implementation on POSIX.

**This repo builds libraries only — there is no game `.exe` here, and building it will never produce one.** The executable is built by *your* game project, which lives in its own directory and links these libraries. Start it by copying [`templates/new-game/`](templates/new-game/): it has the `CMakeLists.txt` that produces the `.exe` and the `main.c` that boots the guest. See [Getting Started, Step 6](docs/GETTING_STARTED.md#step-6-create-your-game-project).

### Integration Pattern

Your recompiled game provides two callback functions that the kernel bridge calls to resolve function addresses:

```c
typedef void (*recomp_func_t)(void);
recomp_func_t recomp_lookup(uint32_t xbox_va);        // Auto-generated dispatch table
recomp_func_t recomp_lookup_manual(uint32_t xbox_va);  // Hand-written overrides
```

The recompiler output (`tools/recomp`) generates these automatically. The xboxrecomp libraries handle everything else — memory layout, kernel calls, graphics, audio, and input.

### Architecture

```
┌─────────────────────────────────────────────────┐
│              Your Game (.exe)                     │
│  ┌──────────┐ ┌──────────┐ ┌──────────────────┐ │
│  │ recomp/  │ │ manual   │ │ game-specific    │ │
│  │ gen/*.c  │ │ overrides│ │ loaders/formats  │ │
│  └────┬─────┘ └────┬─────┘ └────────┬─────────┘ │
│       │             │                │            │
│       └──────┬──────┘────────────────┘            │
│              │ recomp_lookup() / ICALL dispatch    │
├──────────────┼────────────────────────────────────┤
│              │   xboxrecomp libraries             │
│  ┌───────────┴──────────┐                         │
│  │    xbox_kernel        │  Memory layout, file    │
│  │    (kernel_bridge.c)  │  I/O, threading, sync   │
│  └───────────┬──────────┘                         │
│              │                                     │
│  ┌───────┐ ┌┴──────┐ ┌────────┐ ┌──────┐ ┌─────┐│
│  │xbox_  │ │xbox_  │ │xbox_   │ │xbox_ │ │xbox_││
│  │d3d8   │ │dsound │ │apu     │ │nv2a  │ │input││
│  │D3D8→  │ │DSound→│ │MCPX APU│ │NV2A  │ │XPP→ ││
│  │D3D11  │ │mixer  │ │(xemu)  │ │(xemu)│ │XInput│
│  └───────┘ └───────┘ └────────┘ └──────┘ └─────┘│
├──────────────────────────────────────────────────┤
│  Windows: D3D11/XInput/XAudio2; POSIX: SDL3/GL   │
└──────────────────────────────────────────────────┘
```

## Quick Start

### Prerequisites

- **Windows 11/10** (D3D11 backend) — or **Linux** (OpenGL backend; `tools/linux/install_deps.sh`), or the D3D11 backend over Vulkan with `-DXBOXRECOMP_DXVK_NATIVE=ON` (dxvk-native 3.1.1 and vkd3d-shader 2.1, both pinned by sha256)
- **macOS**: homebrew, docker `tools/macos/setup.sh` (Metal backend, or the CPU rasteriser)
- **Python 3.10+** with `capstone` (`pip install capstone`)
- **Visual Studio 2022** (MSVC compiler) on Windows; Clang or GCC elsewhere
- **CMake 3.20+**
- An original Xbox game disc image (you must own the game)

`py -3` below is the Windows Python Launcher — on Linux and macOS use
`python3`, and on a Microsoft Store install that has no `py`, use `python`.

### Step-by-Step

The condensed version. [docs/GETTING_STARTED.md](docs/GETTING_STARTED.md) is
the long one, and the one to read if a step here does not go as written — it
explains *why* each flag is there, which is what you need when your title
behaves differently from the example.

```bash
# 1. Clone this repo
git clone https://github.com/sp00nznet/xboxrecomp.git
cd xboxrecomp

# 2. Extract default.xbe from your Xbox disc image
#    (Use xdvdfs, extract-xiso, or similar tool)
mkdir game_files
# copy default.xbe and game data into game_files/

# 3. Parse the XBE — learn what you're working with
#    --json is NOT optional: step 4 reads the section layout back out of it.
#    The name matters too. Step 4 looks for <xbe stem>_analysis.json beside the
#    XBE, so keep it there and keep the suffix.
py -3 -m tools.xbe_parser game_files/default.xbe --json game_files/default_analysis.json
#    Output: section map, kernel imports, entry point, XDK version

# 4. Disassemble — find all functions
py -3 -m tools.disasm game_files/default.xbe --text-only
#    Output: tools/disasm/output/ (functions.json, xrefs.json, strings.json)
#    --text-only does what it says: only .text. A title with code in its XDK
#    library sections (D3D, DSOUND, XPP...) needs them named explicitly, e.g.
#    --extra-sections XIPS,DOLBY. Drop --text-only to take every code section.

# 5. Identify library functions
py -3 -m tools.func_id game_files/default.xbe -v
#    Output: tools/func_id/output/ (CRT, RenderWare, vtables classified)

# 6. Recover calling conventions and parameter counts
py -3 -m tools.abi_analysis game_files/default.xbe -v
#    Output: tools/abi_analysis/output/abi_functions.json
#    Skipping this still "works", but every function falls back to
#    cdecl / 0 params / int-or-void, so the generated signatures are guesses.

# 6b. Optional: real names instead of sub_XXXXXXXX, if you have Ghidra.
#     FidDb recognises the statically linked CRT/XDK helpers and names a few
#     hundred of them. Do it BEFORE step 8: the recompiler emits whatever name
#     is on the functions.json entry, so the names reach the generated C,
#     crash traces and ABI reports. See docs/GETTING_STARTED.md step 4.5.
XBE=game_files/default.xbe tools/ghidra_naming/run_ghidra.sh
py -3 tools/ghidra_naming/merge_names.py --apply

# 7. Create your game project — this is what becomes the .exe
#    The toolkit is a library; the executable lives in your own project.
cp -r templates/new-game ../mygame        # Windows cmd: xcopy /E /I templates\new-game ..\mygame
#    Then edit:
#      ../mygame/CMakeLists.txt  -> project name, XBOXRECOMP_DIR path
#      ../mygame/src/main.c      -> YOUR_GAME_ENTRY_POINT / XBE path from step 3

# 8. Lift to C — the big one
#    --gen-dir writes the generated code into your game project, where the
#    template's CMakeLists globs src/recomp/gen/*.c. Without it the output
#    lands in this repo (src/game/recomp/gen/) and nothing compiles it.
py -3 -m tools.recomp game_files/default.xbe --all --split 250 --gen-dir ../mygame/src/recomp/gen
#    Output: recomp_0000.c ... recomp_dispatch.c, recomp_funcs.h (millions of
#    lines of C), plus recomp_types.h — the runtime register model the
#    generated code includes. You do not supply that one; if the build says
#    "Cannot open include file: 'recomp_types.h'", this step did not finish.

# 9. Build and run — from the game project, not from xboxrecomp
cd ../mygame
cmake -S . -B build
cmake --build build --config Release
build\Release\your_game_recomp.exe          # named after project() in your CMakeLists
```

### An optional front end

[xboxrecomp-cli](https://github.com/apexJCL/xboxrecomp-cli) (`xbr`, by
[@apexJCL](https://github.com/apexJCL)) wraps this pipeline for game repos.
A game repo describes itself in one `game.toml`, and the CLI provides pinned
toolchains, cross-builds, packaging and a player build wizard. It is
maintained outside this repo and tracks its tags. `regen.sh` and the steps
above stay the documented route (#223).

To emit a starter `game.toml` into a project copied from
[`templates/new-game/`](templates/new-game/), from this toolkit's root:

```bash
py -3 -m tools.new_game ../mygame --toml
```

If `../mygame` does not exist yet, that command copies the template first.
The file follows xboxrecomp-cli's `xbr new` schema; edit the title ID and
pins before using the CLI.

### What To Expect

The first time you run a recompiled game, **it will crash**. That's normal. The process is iterative:

1. **Boot** — get past the entry point (usually straightforward)
2. **Stub** — identify and stub out functions that touch hardware you haven't implemented yet
3. **Fix ICALLs** — indirect calls (vtable dispatches, function pointers) are the hardest 10%
4. **Add runtime** — implement kernel functions, D3D calls, and input as the game needs them
5. **Debug** — use the ICALL trace ring buffer, memory access logging, and your debugger
6. **Iterate** — each crash teaches you something about the game. Fix it and move on.

With Burnout 3 (the first game recompiled with this toolkit), the process from "empty repo" to "game boots and renders textured 3D tracks" took about two weeks of iterative development.

## Repository Structure

```
xboxrecomp/
├── README.md                    # You are here
├── CMakeLists.txt               # Top-level build (builds all runtime libs)
├── tools/                       # The recompilation toolchain (Python)
│   ├── xbe_parser/              # XBE file format parser
│   ├── disasm/                  # x86 disassembler + function detector
│   ├── func_id/                 # Library function identifier
│   ├── abi_analysis/            # Calling convention / param recovery
│   ├── recomp/                  # x86 -> C static recompiler
│   ├── debug_symbols/           # Debug-build symbol recovery
│   ├── symbols/ ghidra_naming/  # Optional symbol-name recovery (Ghidra)
│   ├── ida_naming/              # ... or the same thing through IDA
│   ├── xiso/ xmv/               # Disc image and video container tools
│   ├── conformance/             # Differential tests: lifted C vs the real CPU
│   ├── kernel_audit/            # Kernel import coverage per title
│   ├── linux/ macos/            # Host setup scripts
│   └── fusion/                  # MS Ficl/Fission study tooling
├── src/                         # Runtime libraries (C, link-time)
│   ├── platform/                # Win32 vocabulary + its POSIX implementation
│   ├── kernel/                  # xbox_kernel - Xbox kernel → Win32
│   ├── d3d/                     # xbox_d3d8   - D3D8 → D3D11 graphics
│   ├── audio/                   # xbox_dsound - DirectSound compat
│   ├── apu/                     # xbox_apu    - MCPX APU emulation (xemu)
│   ├── nv2a/                    # xbox_nv2a   - NV2A GPU emulation (xemu)
│   ├── input/                   # xbox_input  - Gamepad → XInput
│   ├── usb/                     # xbox_usb    - MCPX OHCI controllers
│   └── video/                   # xbox_video  - FMV playback + framebuffer window
├── include/xbox/                # Public umbrella header (xboxrecomp.h)
├── tests/                       # Runtime C tests, one CMake project each
├── templates/                   # Starter templates for new projects
│   ├── new-game/                # ** Copy this to start a game project **
│   │   ├── CMakeLists.txt       # Builds the game .exe, links xboxrecomp
│   │   └── src/main.c           # Host entry point: loads XBE, boots guest
│   └── runtime/                 # Runtime shim templates
│       ├── recomp_types.h       # Register model + ICALL macros
│       ├── xbox_memory.h        # Memory layout helpers
│       └── kernel_stubs.h       # Kernel function stub templates
└── docs/                        # Documentation
    ├── pipeline/                # Step-by-step pipeline guides
    ├── technical/               # Deep technical documentation
    ├── formats/                 # Xbox file format references
    └── runtime/                 # Runtime implementation guides
```

## Documentation

### Start Here
- **[Getting Started Guide](docs/GETTING_STARTED.md)** — End-to-end walkthrough from XBE to running game
- **[Documentation Index](docs/INDEX.md)** — Every document in one place, and the same pages again by symptom
- **[Decompilation Guide](docs/DECOMP.md)** — Using this as a function splitter instead: one byte-exact `.s` per function, with signatures and the call graph. You never run the recompiler
- **[Tools Reference](tools/README.md)** — Detailed usage for every pipeline tool
- **[Runtime Libraries](src/README.md)** — Architecture, build instructions, integration guide

### Per-Module API Reference
- [xbox_kernel](src/kernel/README.md) — Memory layout, file I/O, threading, sync, crypto, EEPROM, SMBus
- [xbox_d3d8](src/d3d/README.md) — D3D8 interface, register combiners, vertex shaders, texture unswizzle
- [xbox_dsound](src/audio/README.md) — DirectSound buffers, 3D audio, mixbins
- [xbox_apu](src/apu/README.md) — MCPX APU voice processor, mixer, MMIO
- [xbox_nv2a](src/nv2a/README.md) — NV2A GPU registers, push buffer, PGRAPH→D3D11
- [xbox_input](src/input/README.md) — Gamepad state, vibration, button mapping

### Pipeline Guides
- [Extracting and Parsing XBE Files](docs/pipeline/01-xbe-parsing.md)
- [Disassembly and Function Detection](docs/pipeline/02-disassembly.md)
- [Function Identification](docs/pipeline/03-function-id.md)
- [x86 to C Lifting](docs/pipeline/04-lifting.md)
- [Building the Runtime](docs/pipeline/05-runtime.md)
- [Iterative Debugging](docs/pipeline/06-debugging.md)

### Technical Deep Dives
- [The Register Model](docs/technical/register-model.md) — Why global registers work and how the stack is simulated
- [Memory Layout Reproduction](docs/technical/memory-layout.md) — CreateFileMapping, mirror views, and address space tricks
- [Indirect Call Dispatch](docs/technical/indirect-calls.md) — The RECOMP_ICALL problem and how to solve it
- [D3D8 to D3D11 Translation](docs/technical/d3d-translation.md) — Bridging Xbox's graphics API to modern DirectX
- [NV2A Shader Translation](docs/technical/nv2a-shaders.md) — Register combiners and vertex microcode to HLSL
- [D3D8LTCG Device Context](docs/technical/d3d8ltcg-device-context.md) — Device field map, PB ring management, stub calling conventions
- [Xbox Kernel Replacement](docs/technical/kernel-replacement.md) — Mapping Xbox kernel ordinals to Win32
- [SEH and Exception Handling](docs/technical/seh-handling.md) — Structured exception handling in recompiled code
- [Lessons Learned](docs/technical/lessons-learned.md) — What worked, what didn't, mistakes to avoid
- [Gap Analysis vs xemu](docs/technical/gap-analysis.md) — What's implemented, what's missing, prioritized roadmap
- [Pushbuffer Executor](docs/technical/pushbuffer-executor.md) — Executing a statically linked XDK D3D title's pushbuffer: DMA-engine walk, answering the title, fixed-function transform and lighting, anti-aliased surfaces, render back ends
- [Microsoft's Own Recompiler](docs/technical/ms-fusion-recompiler.md) — White-room analysis of Ficl/Fission: pipeline, address map, HLE boundary
- [Ficl/Fission Codegen Teardown](docs/technical/ms-fusion-codegen-teardown.md) — IDA/Hex-Rays teardown of both their translators, and how it reframes our roadmap
- [SVOD Extraction](docs/technical/svod-extraction.md) — reading the BC package container to get the donor title's guest XBE out, and the validation gate that catches a plausible-looking bad extraction
- [Burnout 3 Reunification](docs/technical/burnout3-reunification.md) — bringing the origin title back onto the extracted toolkit: what's done, and the threading gate that makes the runtime a merge not a swap

### Xbox Formats
- [XBE File Format](docs/formats/xbe.md) — Xbox executable format reference
- [Xbox Kernel Exports](docs/formats/kernel-exports.md) — All 366 kernel functions documented

## How It Works

The interesting parts each have their own document rather than a summary here,
so there is one place to keep correct:

- **[The Register Model](docs/technical/register-model.md)** — why the guest
  registers are globals (and thread-local), how the guest stack is simulated,
  and why every recompiled function is `void f(void)`.
- **[Memory Layout](docs/technical/memory-layout.md)** — reproducing the Xbox
  address space with `CreateFileMapping` + 28 mirror views, and why
  `VirtualAlloc` cannot do it (mirrors must alias the same physical pages, not
  copy them).
- **[Indirect Call Dispatch](docs/technical/indirect-calls.md)** — `call [eax+0x10]`
  with no compile-time target. The hardest part of any bring-up.
- **[NV2A Shader Translation](docs/technical/nv2a-shaders.md)** — register
  combiners and vertex microcode to HLSL, both translated at runtime and cached.
- **[SEH and Exception Handling](docs/technical/seh-handling.md)** — how
  `__SEH_prolog`/`__SEH_epilog` are detected per title and bridged.

## Games That Work Well As Targets

Based on our experience with Burnout 3, the best candidates for Xbox static recomp share these traits:

| Factor | Easier | Harder |
|--------|--------|--------|
| **Engine** | RenderWare (shared patterns) | Custom engine (unique quirks) |
| **Threading** | Single-threaded | Multi-threaded with sync |
| **GPU usage** | Standard D3D8 calls | NV2A push buffer microcode |
| **Code size** | Small .text section | Large with LTCG |
| **Online** | Offline only | Xbox Live dependent |
| **PC port** | No PC version (worth the effort!) | Good PC port exists |

See [docs/technical/candidate-games.md](docs/technical/candidate-games.md) for a detailed list of promising targets.

## Projects Using This Toolkit

Ports built on xboxrecomp, by sp00nznet and the community. The version column is
the xboxrecomp release each project's toolkit copy is based on; "fork" means the
project carries its own patches on top. Status comes from each project's own
README (October 2026): **Playable** means you can play the game; **Booting** means
the game's own code runs but does not reach gameplay yet; **Early** means the code
is lifted to C but does not run yet. Follow the link for the full picture.

Missing a project, or is a row out of date? Open a pull request that edits this table.

| Game | Creator | Repository | xboxrecomp version | Platforms | Status |
|------|---------|------------|--------------------|-----------|--------|
| 007: Nightfire | [@limeylicious](https://github.com/limeylicious) | [limeylicious/Nightfire-Windows-Port](https://github.com/limeylicious/Nightfire-Windows-Port) | v0.8 | Windows | Playable |
| Amped 2 | [@bertibertig](https://github.com/bertibertig) | [bertibertig/Amped2-Recomp](https://github.com/bertibertig/Amped2-Recomp) | v0.14.0 (fork) | Linux; Windows experimental | Playable |
| BLiNX 2: Masters of Time & Space | [@apexJCL](https://github.com/apexJCL) | [apexJCL/blinx2-recomp](https://github.com/apexJCL/blinx2-recomp) | v0.14.0 (fork) | macOS, Linux / Steam Deck (Proton), Windows (untested) | Playable |
| Blood Wake | [@sp00nznet](https://github.com/sp00nznet) | [sp00nznet/bloodwake](https://github.com/sp00nznet/bloodwake) | main | Windows | Early |
| Burnout 3: Takedown | [@sp00nznet](https://github.com/sp00nznet) | [sp00nznet/burnout3](https://github.com/sp00nznet/burnout3) | v0.12.0 | Windows | Playable |
| Dead or Alive Xtreme Beach Volleyball | [@NoRain211](https://github.com/NoRain211) | [NoRain211/doaxvb-re](https://github.com/NoRain211/doaxvb-re) | v0.5 (fork) | Windows, macOS, Linux | Playable |
| Def Jam: Fight for NY | [@vyanhursky](https://github.com/vyanhursky) | [vyanhursky/DefJamFFNY-recomp](https://github.com/vyanhursky/DefJamFFNY-recomp) | v0.16.0 (fork) | Windows, macOS, Linux / Steam Deck | Playable |
| Jet Set Radio Future | [@andeecollard](https://github.com/andeecollard) | [andeecollard/jsrf-recomp](https://github.com/andeecollard/jsrf-recomp) | v0.8.0 (fork) | macOS (Apple Silicon); Windows experimental | Playable |
| Kung Fu Chaos | [@maxiumpro](https://github.com/maxiumpro) | [maxiumpro/kungfuchaos-recomp](https://github.com/maxiumpro/kungfuchaos-recomp) | fork | Windows | Playable |
| Mortal Kombat: Deadly Alliance | [@FOTLabs](https://github.com/FOTLabs) | [FOTLabs/mkda-nx](https://github.com/FOTLabs/mkda-nx) | v0.12.0 (fork) | Nintendo Switch | Playable |
| SSX 3 | [@koenhendriks](https://github.com/koenhendriks) | [koenhendriks/SSX3-recomp](https://github.com/koenhendriks/SSX3-recomp) | v0.13.1 (fork) | Windows, Linux | Playable |
| SSX 3 | [@bertibertig](https://github.com/bertibertig) | [bertibertig/SSX3-Recomp](https://github.com/bertibertig/SSX3-Recomp) | v0.14.0 (fork) | Linux; Windows experimental | Playable |
| SSX Tricky | [@MatiasRiveraC](https://github.com/MatiasRiveraC) | [MatiasRiveraC/SSX-Tricky-PC](https://github.com/MatiasRiveraC/SSX-Tricky-PC) | v0.5 (fork) | Windows | Playable |
| StarCraft: Ghost | [@aknavj](https://github.com/aknavj) | [aknavj/scghost-recomp](https://github.com/aknavj/scghost-recomp) | v0.12.0 (fork) | Windows | Playable |
| Wreckless: The Yakuza Missions | [@sp00nznet](https://github.com/sp00nznet) | [sp00nznet/wreckless](https://github.com/sp00nznet/wreckless) | main | Windows | Booting |
| Xbox Dashboard (build 3944) | [@sp00nznet](https://github.com/sp00nznet) | [sp00nznet/xboxdashboard](https://github.com/sp00nznet/xboxdashboard) | main | Windows | Booting |

## How You Can Help

This is an emerging field. Here's how you can contribute:

1. **Try it on a new game** — Pick an Xbox exclusive, follow the pipeline, and see how far you get. Even partial results teach us about the toolchain's gaps.
2. **Improve the lifter** — Coverage is good but unquantified; the honest signal is that an unhandled instruction lifts to a bare `/* mnemonic */` comment, so grepping generated output for those finds the gaps. Segment prefixes and the rarer x87/SSE forms are where they cluster.
3. **Document Xbox formats** — Every game has its own asset formats. Document what you discover.
4. **Build runtime components** — Better D3D8 emulation, audio, networking — the runtime layer is where most per-game work happens.
5. **Share your findings** — Write up what you learn. The Xbox modding/preservation community benefits from every discovery.

Not sure where to start, or want to sanity-check an idea first? Ask in the
[Discord](https://discord.gg/CRpzGWZFcu) — several of the people working on
ports and on the lifter are there.

## Dependencies

The toolchain is intentionally lightweight:

```
Python 3.10+
capstone        # x86 disassembly  (pip install capstone)
pytest          # test suite only  (pip install pytest)
```

That's it for the core pipeline — no IDA, no Ghidra, no proprietary tools. Just the standard library + Capstone. (Optional `tools/ghidra_naming` and `tools/ida_naming` helpers use headless Ghidra or IDA purely to recover symbol names; neither is ever required to produce a working build.)

### Running the tests

```
py -3 -m pytest tools/       # unit tests
py -3 -m tools.conformance   # differential: lifted C vs the real CPU
```

Several unit tests compile the lifter's own output and sweep it against x86's
definitions — they are the real proof for the shift, flag and x87 work, and
each is paired with a negative control that feeds the harness the pre-fix
expression and requires it to fail. They need a C compiler on `PATH`, and
**skip rather than fail without one**, so check the skip count: a clean run is
1097 passed / 3 skipped (platform skips on Windows). If clang is installed but not on `PATH`:

```bash
export PATH="/c/Program Files/LLVM/bin:$PATH"   # Git Bash
```

The unit tests are fast and need no game files. The conformance suite goes
further: it assembles each snippet, lifts the resulting bytes, then runs the
lifted C *and the original instructions* over the same inputs and requires them
to agree. The CPU executing those instructions is the oracle — no model to be
wrong. See [Conformance Testing](docs/technical/conformance-testing.md).

### Running the tests (Linux and macOS)

That oracle has to be 32-bit x86. On Windows a 32-bit MSVC supplies one.
Everywhere else Docker containers stand in for the toolchain while the lifting stays on
the host. Run the setup once:

```bash
bash tools/macos/setup.sh --test        # adds the images (~2.2 GB, ~10 min)
```

After that **the suite runs exactly as it does on Windows** — the commands below
are the commands, no platform-specific runner:

```bash
py -3 -m tools.conformance                  # snippets + corpus
py -3 -m tools.conformance --only snippets
py -3 -m tools.conformance --xbe tools/conformance/test.xbe
```

| image | phase | cost |
|---|---|---|
| `xboxrecomp-gcc-i386` | snippets | ~280 MB, under a minute |
| `xboxrecomp-msvc-amd64` | corpus, XBE — compiles and links | ~975 MB, ~5 min |
| `xboxrecomp-msvc-wine` | corpus, XBE — runs the 32-bit harnesses | ~985 MB, ~4 min |

The snippet image is GCC and builds in seconds. The other two carry MSVC under
Wine and each download ~1.5 GB from Microsoft, so setup says what it is about to
do before building them. See
[tools/conformance/msvc-wine/](tools/conformance/msvc-wine/) for why corpus and
XBE need the real MSVC where snippets do not, and why it takes two images.

If you fix a lift, add the case.

The runtime's own C tests live in `tests/`, one CMake project each. On a Linux
host, [tests/proton_run.sh](tests/proton_run.sh) runs the mingw-built Windows
ones under Proton as ctest's emulator; its header has the commands.

The runtime libraries (C) use:
- MSVC (Visual Studio 2022) or MinGW-w64 on Windows; Clang or GCC on Linux/macOS
- Windows SDK (D3D11, DXGI, XInput, XAudio2, waveOut, Media Foundation)
- Linux/macOS: SDL3 (3.2 or newer), libepoxy, pkg-config
  - SDL3 packages: Homebrew `sdl3`, Fedora 41+, Ubuntu 25.04+, Debian 13 and
    Arch. On Ubuntu 24.04 or Debian 12, build SDL3 from its release tarball:
    `cmake -S SDL3-<ver> -B build && cmake --build build && cmake --install build`,
    then point CMake at it with `SDL3_DIR` or `CMAKE_PREFIX_PATH`.
  - SDL3 reads `SDL_AUDIO_DRIVER` and `SDL_VIDEO_DRIVER`; the runtime still
    accepts SDL2's `SDL_AUDIODRIVER` and `SDL_VIDEODRIVER`.
- CMake 3.20+
- No other external dependencies — all hardware emulation code is self-contained

## FAQ

**Q: Is this legal?**
A: This project provides tools and documentation. You must own a legitimate copy of any game you recompile. No copyrighted game code or assets are included in this repository.

**Q: How is this different from an emulator?**
A: Emulators interpret or JIT-compile code at runtime. Static recompilation translates the entire binary ahead of time into native C code that compiles to a regular `.exe`. There's no CPU emulation at runtime — the recompiled functions execute directly.

**Q: Can I use this on Xbox 360 games?**
A: No. Xbox 360 uses PowerPC (big-endian, different ISA). See [XenonRecomp](https://github.com/hedge-dev/XenonRecomp) for Xbox 360 static recompilation. This toolkit is specifically for the original Xbox's x86 code.

**Q: How long does it take to get a game running?**
A: It depends on the game's complexity. Burnout 3 went from zero to "boots and renders 3D tracks" in about two weeks. Simple games might be faster; complex ones with custom engines could take longer. The toolchain handles the mechanical translation — the real work is building the runtime shims and debugging indirect calls.

**Q: Why C output instead of direct x86-64 binary translation?**
A: C is portable, debuggable, and the compiler optimizes it for you. You can read the output, set breakpoints in it, and modify individual functions. Direct binary translation would be faster to run but impossible to debug or modify.

## License

**MIT** — see [LICENSE](LICENSE). Third-party components keep their original
licence:

| Component | Licence | Copyright |
|---|---|---|
| the MCPX APU sources in `src/apu/` | LGPL-2.1-or-later | espes; Jannik Vogel; Matt Borgerson |
| `src/nv2a/nv2a_regs.h` | LGPL-2.1-or-later | espes; Jannik Vogel |
| microui in `third_party/microui/` | MIT | rxi |
| stb in `third_party/stb/` | MIT or public domain | Sean Barrett |
| Atkinson Hyperlegible in `third_party/fonts/` | SIL OFL 1.1 | Braille Institute of America |
| everything else | MIT | sp00nz and contributors |

The APU and the NV2A register definitions were extracted from
[xemu](https://github.com/xemu-project/xemu) and are that project's work, not
ours. LGPL-2.1 expressly permits linking them from MIT or proprietary code, so
a recompiled game is unaffected; what it asks is that the notices stay, the
source stays available, and users can relink against a modified library.
[LICENSES/LGPL-2.1.txt](LICENSES/LGPL-2.1.txt) is the verbatim licence text —
shipping it alongside those files is a requirement, not a courtesy.

Not every file under `src/apu/` and `src/nv2a/` is xemu-derived. See
[NOTICE](NOTICE) for the exact list, each with the copyright it actually
carries — including algorithms we implemented ourselves but learned from xemu,
credited there even where no licence obligation attaches.

## Contributors

xboxrecomp is built by more than one person. See
**[CONTRIBUTORS.md](CONTRIBUTORS.md)** for who did what — including the people
who never sent a patch and still moved the project further than a patch would
have, by finding the wall everyone else was about to hit.

Thank you, all of you.

## Credits

Built with [Claude Code](https://claude.ai) (Anthropic) — proving that AI-assisted systems programming can tackle problems previously considered impractical.

Human contributors are credited in [CONTRIBUTORS.md](CONTRIBUTORS.md); the
third-party code we build on is credited in [NOTICE](NOTICE).

## Changelog

Versions start at v0.1.0 with the initial public release; earlier entries were
reconstructed from the commit history, so they are dated by when the work
actually landed rather than by any tag that existed at the time.

### v0.19.0 — *"Out of Turn"* (December 2026)

*Forty-nine PRs, and the bugs that mattered most in them happened in the wrong
order. A guest critical section's Leave could arrive before its waiter had
made the semaphore to sleep on, so the wakeup went nowhere and the waiter slept
on a free lock forever. Audio methods a title sent while the APU front end was
trapped ran at once, ahead of the trap, and overwrote the method the interrupt
routine was about to read; Halo then used a float as a voice index. A 32-bit
`div` read its divisor again after the quotient had already replaced EAX. When
the pushbuffer ring wrapped, the scan walked the commands before the title's
JUMP, so Halo ran stale data as GPU commands. Each piece was right; it just
came at the wrong moment.*

**Contributed: NV2A fixed function and the software rasteriser**

Most of this is Splinter Cell, Halo and Burnout 3 getting the parts of D3D's
fixed-function pipeline the executor never had.

- **Fixed-function geometry sent inline is transformed** (`INLINE_ARRAY`,
  `SET_VERTEX*`), so Burnout 3's traffic lights and oncoming headlight glows
  appear —
  *[@rtaranu](https://github.com/rtaranu)* (#359)
- **Emission and ambient come from the vertex colours** when the title asks,
  so Splinter Cell's floors and walls are no longer dark brown —
  *[@rtaranu](https://github.com/rtaranu)* (#362)
- **Texture matrices and texture generation** (eye-space normal, reflection
  vector and sphere map). The noise Splinter Cell scrolls over its night
  vision now moves, and its office windows reflect a world that follows the
  camera —
  *[@rtaranu](https://github.com/rtaranu)* (#363, #364)
- **The fixed function divides by w the way D3D's vertex programs do**, so a
  pass drawn over it with depth `EQUAL` (Splinter Cell's lights) no longer
  breaks into dots —
  *[@rtaranu](https://github.com/rtaranu)* (#372)
- **Shadow maps.** Depth textures are sampled with the shadow compare (#373).
  A depth buffer read back as a colour texture gives its real depth words, not
  a bright band across the top of the picture (#374). Polygon offset is
  applied to filled triangles, so a surface no longer shadows itself in dotted
  ripples (#375). Splinter Cell's lamps now cast the shadows of windows, blinds
  and guards —
  *[@rtaranu](https://github.com/rtaranu)*
- **Colours and fog are interpolated in perspective**, as every NV2A
  attribute is. A large triangle takes the colour of the right corner, and
  Splinter Cell's light beams are no longer black —
  *[@rtaranu](https://github.com/rtaranu)* (#376)
- **The near-plane clip keeps a far corner's real weight** when that corner is
  extremely far behind the eye, so Fable's cutscenes lose their tall white
  wedges —
  *[@rtaranu](https://github.com/rtaranu)* (#394)
- **AY8 textures read as luminance and alpha** instead of opaque white:
  Halo's crosshair, motion tracker, shield bar and sun mask —
  *[@rtaranu](https://github.com/rtaranu)* (#360)
- **A vertex program that writes only part of its position gets w = 1**, so
  Halo's sun mask and water ripples stay on screen —
  *[@rtaranu](https://github.com/rtaranu)* (#361)
- **Interpolated depth stays inside its triangle's range.** A movie quad drawn
  exactly at the far plane rounded to just past it in scattered pixels and
  failed the depth test, which streaked Burnout 3's title, menus and tutorial
  videos. The clamp is to the corners' own depths rather than the whole zeta
  range, so geometry wholly beyond the far plane still stays hidden —
  *[@Mr-NET247](https://github.com/Mr-NET247)* (#355)
- **The three most common register-combiner programs run directly**
  (texture × diffuse, with and without fog, and texture copy), checked bit for
  bit against the interpreter over 329,760 cases: about 30% more frames in
  Crash Tag Team Racing —
  *[@Toys0125](https://github.com/Toys0125)* (#354)
- On Windows, a batch below the threads' threshold counts one worker, as on
  POSIX —
  *[@rtaranu](https://github.com/rtaranu)* (#371)

**Contributed: the pushbuffer**

- **When the ring wraps, the segment scan follows the title's JUMP** instead
  of guessing where the ring starts. A title that made a second D3D device
  (Halo) ran stale data as GPU commands and crashed —
  *[@rtaranu](https://github.com/rtaranu)* (#369)
- **The segment scan stops at the end of the contiguous window**, rather than
  following a CALL or JUMP onto the no-access page past it (Halo's first
  frame) —
  *[@rtaranu](https://github.com/rtaranu)* (#368)
- **Software methods can trap to the title's own graphics interrupt**, as on
  the console, so XDK 3925 titles such as Halo get past their first `Present`
  instead of waiting forever for a flip. Windows only, off by default:
  `RECOMP_PGRAPH_TRAP=1` —
  *[@rtaranu](https://github.com/rtaranu)* (#377)
- **Indices and inline vertices are taken in runs**, and
  `RECOMP_PB_EXEC_VERBOSE` is no longer looked up on every draw —
  *[@rtaranu](https://github.com/rtaranu)* (#365)
- **Cheaper vblank-ack checks, and event-handle lookups that stop at the
  highest slot in use**, which frees host CPU in titles that kick the GPU or
  signal workers every frame (JSRF) —
  *[@moff3tt](https://github.com/moff3tt)* (#388)

**Contributed: kernel**

- **`RtlTryEnterCriticalSection` uses the same lock as Enter and Leave.** It
  kept a host-lock table of its own, so a lock a title took with TryEnter and
  dropped with Leave was never released. Fable's loader froze at the end of
  its intro movies —
  *[@rtaranu](https://github.com/rtaranu)* (#379)
- **A guest-bytes critical section no longer loses a wakeup** when a thread
  starts waiting just as the owner releases (`RECOMP_CS_MODE=guest`) —
  *[@rtaranu](https://github.com/rtaranu)* (#382)
- **A new thread's TIB starts at its own IRQL**, not its creator's raised one.
  MechAssault bug-checked (`0xA`) when its save worker exited at the end of a
  mission —
  *[@rtaranu](https://github.com/rtaranu)* (#396)
- **Room for 32 live worker stacks** (was 8). Past the cap the run stops with a
  message, where it used to run the worker inline and hang if the worker ever
  idled. Fable keeps ten —
  *[@rtaranu](https://github.com/rtaranu)* (#378)
- **Read-only opens use the host's disk cache** despite no-buffering, so a
  title that holds a lock across a stream read (MechAssault's music thread) no
  longer stalls its main thread on every disk wait. Handles that can write
  keep no-buffering —
  *[@rtaranu](https://github.com/rtaranu)* (#366)
- **A read on an asynchronous file leaves its position alone**, as on NT. A
  loader that moves its own cursor (Burnout 2's `traffic.tra`) skipped every
  other chunk and crashed loading a track. Under `RECOMP_ASYNC_IO`, on both
  backends —
  *[@rtaranu](https://github.com/rtaranu)* (#393)
- **`RECOMP_ETH_LINK=0` reports no Ethernet cable**, so a title that asks for
  a DHCP address at boot (Burnout 3) gives up at once instead of waiting out
  ten seconds of timeouts —
  *[@rtaranu](https://github.com/rtaranu)* (#381)

**Contributed: audio**

- **The APU holds a title's methods while its front end is trapped** and runs
  them in order on resume, and **cuts a self-linked idle voice out of its
  list**. JSRF's level music stopped dropping out and the game stopped
  freezing after a few minutes; Halo hits the self-linked case too —
  *[@moff3tt](https://github.com/moff3tt)* (#387)
- **Only a trap writes `FEDECMETH`/`FEDECPARAM`**, so a method sent while the
  front end is trapped cannot overwrite the one the interrupt routine reads —
  *[@rtaranu](https://github.com/rtaranu)* (#367)
- **Windows audio queues 6 × 512 samples (64 ms) by default**, so Def Jam:
  Fight for NY no longer crackles through its opening scene in borderless
  fullscreen, where each `Present` blocks on vblank. Closes #259 —
  *[@vyanhursky](https://github.com/vyanhursky)* (#344)
- **macOS and Linux audio no longer underruns the moment the device opens**,
  and on macOS the APU thread's waits are no longer coalesced into 100 ms gaps
  during loading (Burnout 3's boot audio) —
  *[@Mr-NET247](https://github.com/Mr-NET247)* (#356)
- **`RECOMP_MUTE=1` silences the device and nothing else.** The mix, pacing
  and the `RECOMP_AUDIO_WAV` recording carry on, so scripted runs stay quiet
  and can still be checked for sound —
  *[@koenhendriks](https://github.com/koenhendriks)* (#383)

**Contributed: input**

- **Pad movies.** `RECOMP_PAD_RECORD`, `RECOMP_PAD_MOVIE` and
  `RECOMP_PAD_SYNC` record pad input against the title's own frame count and
  replay it in segments joined by checkpoints, so a played session becomes a
  repeatable regression test. Off and free when unset. Not carried in this
  fork, whose pad script, pad record and pad session harness reads
  `RECOMP_PAD_RECORD` with another meaning —
  *[@moff3tt](https://github.com/moff3tt)* (#389)
- **`xbox_FramebufferKeyPresses`** counts a key's presses since the last read,
  so a hotkey polled once a frame no longer misses a quick tap —
  *[@koenhendriks](https://github.com/koenhendriks)* (#384)

**Contributed: the lifter**

- **8- and 16-bit `div`/`idiv` divide AX or DX:AX** and write AL/AH or AX/DX,
  where they divided EDX:EAX and overwrote both registers. `cwd` and
  register-form `xadd` are lifted instead of being silent no-ops, and an
  `adc`/`setc` after `rol`/`ror` reads the bit the rotate wrapped round —
  *[@WNBDEV](https://github.com/WNBDEV)* (#348), reported by
  *[@dean-k-pearce](https://github.com/dean-k-pearce)* (#318)
- **`cmpxchg8b` is one atomic 64-bit compare-and-swap**, where it did nothing.
  `InterlockedCompareExchange64` and SList push/pop retry loops spun forever or
  wrongly believed they had won —
  *[@Jawschamp](https://github.com/Jawschamp)* (#351)
- **FPU state save and restore** (`fninit`, `fnstenv`/`fldenv`,
  `fxsave`/`fxrstor`) **and `fxtract` are lifted.** Code that saved the FPU or
  XMM state around its work got back whatever memory held. The `fnsave` image
  now carries the tag word and reserved bits the CPU writes —
  *[@Jawschamp](https://github.com/Jawschamp)* (#353)
- **`pminub`, `pmaxub`, `pmulhuw` and `maskmovq`** on MMX registers are lifted
  instead of skipped —
  *[@Jawschamp](https://github.com/Jawschamp)* (#350)
- **A jump table with null slots is read past the hole** (MSVC splitting one
  dispatch across two tables), so its later arms are lifted: DOA2U's lobby
  life and timer settings —
  *[@NoRain211](https://github.com/NoRain211)* (#397)
- **`mov edi, edi` filler before a switch table no longer cuts the function
  short**, so its arms stay in the function. Alter Echo froze loading a save —
  *[@WNBDEV](https://github.com/WNBDEV)* (#347)

**Contributed: the recompiler and tools**

- **`--split-functions N`** (opt-in) emits very large functions as chunks
  that MSVC optimises quickly. Burnout 3's Release build drops from 7:09 to
  1:17, with nothing left unoptimised —
  *[@rtaranu](https://github.com/rtaranu)* (#392)
- **Each function is decoded once** instead of three or four times: about 20%
  faster translation, byte-identical output (#391). **The disassembler's tail
  probes stop repeating their work**: function discovery is 1.5–2x faster on
  large titles, byte-identical on Halo and Fallout: Brotherhood of Steel
  (#390). **fpdiff splits the MSVC listing once**, about 4x faster (#385) —
  *[@rtaranu](https://github.com/rtaranu)*
- **`tools.new_game DIR --toml`** writes a starter `game.toml` for the
  optional xboxrecomp-cli front end, as proposed on #223. The default
  `templates/new-game` route is unchanged —
  *[@Jawschamp](https://github.com/Jawschamp)* (#352)

**Contributed: tests**

- **The C tests and compiled pytest fixtures run side by side** under
  `ctest -j` and `pytest -n` without overwriting each other's files —
  *[@rtaranu](https://github.com/rtaranu)* (#386)
- **Three guest-CPU checks test the lock's decision**, not which thread the
  host happened to schedule, so they stop failing on a busy machine —
  *[@rtaranu](https://github.com/rtaranu)* (#395)
- **`-lm` is linked after the sources**, so the compile-and-run tests pass on
  Debian and Ubuntu linkers, and on Windows clang, which has no libm —
  *[@Jawschamp](https://github.com/Jawschamp)* (#345)
- **The conformance snippets and the lifter fuzzer run directly on 64-bit
  Linux** with gcc multilib, with no Docker image to build —
  *[@WNBDEV](https://github.com/WNBDEV)* (#349)

**Maintainer**

- **Under `RECOMP_CS_MODE=guest`, Enter's claim of a zeroed critical section
  left it marked free.** The claim set LockCount to -1 while the caller owned
  it. A racing Enter could take it too, and the owner's Leave took LockCount to
  -2, after which the section was stuck for good. Found in review of
  #379/#382.
- **The 32-bit `div`/`idiv` read their divisor once.** The second read came
  after EAX held the quotient, so `div eax` gave the wrong remainder and
  `div [eax+8]` read through the quotient. That is the other half of #318.
- Merge-time fixes: #393's position save goes through the kernel's own file
  calls, so the POSIX runtime builds; #352 escapes a quoted name and checks its
  arguments before copying the template; #374's depth-texture lookup resolves
  each buffer's address once rather than per texel; #389's recorded checkpoint
  logs as a wait; #394's test gets the PGRAPH stubs #377 added to the
  other fixtures; `RECOMP_MUTE` gets its environment-variables row.

**Testing**

- A clean run is now **1097 passed / 3 skipped** (all three are platform
  skips on Windows: a POSIX-only symbol, a pthreads harness, and libm under the
  MSVC ABI), up from 1023, plus 7,526 conformance vectors with no mismatches on
  an AMD host, up from 6,368.

### v0.18.0 — *"Wrong Grain"* (November 2026)

*Thirty-two PRs, and most of them are the right thing counted in the wrong
unit. The kernel handed out virtual memory on 4 KB boundaries where the console
uses 64 KB, so Unreal Engine 2 freed Splinter Cell's level table into the wrong
pool. The utility drive always reported 16 KB clusters, so Turok: Evolution,
which asks for 64 KB, quit at boot. The voice processor ran a 256-sample period
in one burst where the hardware runs a 32-sample frame every 0.67 ms. MSVC's
`memcpy` jump table starts at slot 1, so a measurer that counted from slot 0
found nothing there. In every case the value was close enough to look right.*

**Contributed: kernel and memory**

- **Kernel-chosen virtual addresses are 64 KB-aligned**, as on the console.
  Unreal Engine 2's `FMallocXbox` indexes its pools by address bits 16-23, so a
  4 KB-aligned pool straddled two slots. In Splinter Cell a live pool holding
  the level table was released and re-zeroed, and the game crashed at startup —
  *[@rtaranu](https://github.com/rtaranu)* (#331)
- **A merged-away heap slot keeps its address.** The block table is
  binary-searched by address, and zeroing a merged slot sent lookups to the
  wrong block. That cost `MmGetPhysicalAddress` its names, and Dead or Alive
  Xtreme Beach Volleyball's intro movie hissed on every lap —
  *[@rtaranu](https://github.com/rtaranu)* (#330)
- **Reused contiguous pages come back writable**, with the protection the
  caller asked for. `MmAllocateContiguousMemoryEx` ignored `Protect`, so a
  block a title had made read-only faulted when the allocator zeroed it —
  *[@rtaranu](https://github.com/rtaranu)* (#337)
- **Large free heap blocks are split.** A freed 6.8 MB streaming buffer was
  handed whole to the next small request, so Kung Fu Chaos ran out of heap
  when a load was cancelled and restarted. `RECOMP_HEAP_SPLIT=0` turns the
  split off —
  *[@maxiumpro](https://github.com/maxiumpro)* (#268)
- **Heap pages are named by their RAM-mirror alias**, so a heap page and a
  contiguous-window page never share a physical number. On Def Jam: Fight for
  NY a fan translation's larger string table put a heap block over the music
  stream's numbers and the music crackled. The OHCI fold from
  *[@rtaranu](https://github.com/rtaranu)* keeps Splinter Cell's pad alive.
  `RECOMP_PHYS_RAM_ALIAS=0` restores the old naming —
  *[@vyanhursky](https://github.com/vyanhursky)* (#286)
- **The utility drive reports the cluster size the XBE asked for.** XAPI
  formats the cache partition with the size in the init flags, then checks it.
  Turok: Evolution asks for 64 KB and exited at boot —
  *[@danfreitas97](https://github.com/danfreitas97)* (#321)
- **Opt-in widescreen and 480p EEPROM flags** (`RECOMP_VIDEO_WIDESCREEN=1`,
  `RECOMP_VIDEO_480P=1`), the follow-up to #301. The default stays NTSC 4:3
  480i —
  *[@Tzeentchnet](https://github.com/Tzeentchnet)* (#320)
- **Case folding runs on every host.** On a case-insensitive host the fold
  returned early and handed back the spelling the title asked for, so macOS
  and Linux resolved Burnout 3's `D:\tracks` to different names —
  *[@dplewis](https://github.com/dplewis)* (#317)
- **`FILE_NON_DIRECTORY_FILE` refuses a directory on POSIX**, as the Win32
  backend already did —
  *[@dplewis](https://github.com/dplewis)* (#316)

**Contributed: audio**

- **The voice processor runs one 32-sample frame at a time**, 0.67 ms apart as
  on the hardware, instead of eight back to back and then a sleep. A title that
  stops a voice and spins until the walk retires it waited up to 7 ms each
  time, and Burnout 3's crash mode stops about 900 sounds in five minutes. On
  by default; `RECOMP_APU_PACE_FRAMES=0` restores the old pacing —
  *[@rtaranu](https://github.com/rtaranu)* (#341)
- **Idle-voice traps take turns.** Each frame trapped on the first idle voice
  in the list, so a voice the title left listed hid every one behind it.
  MechAssault hung loading its first mission —
  *[@rtaranu](https://github.com/rtaranu)* (#340)
- **`voice_set_mask` writes its field atomically.** The frame thread's
  envelope write could put back a `VOICE_OFF`'s active bit —
  *[@rtaranu](https://github.com/rtaranu)* (#334)
- **`RECOMP_APU_SSL_ADVANCE=1`** lets a stream voice go on through an empty
  segment list, which is what DirectSound expects, instead of keeping it there
  as xemu does. Off by default —
  *[@rtaranu](https://github.com/rtaranu)* (#342)

**Contributed: NV2A**

- **2D quads sent with RHW 0 are drawn.** The reciprocal makes `w` infinite,
  and the clip test dropped them: menus and movie frames went missing —
  *[@rtaranu](https://github.com/rtaranu)* (#343)
- **A colour clear marks its surface as drawn.** A frame that only cleared and
  then CPU-blitted presented the previous buffer, so Splinter Cell's Bink intro
  never showed —
  *[@rtaranu](https://github.com/rtaranu)* (#332)
- **A reusable fake-backend fixture and contract test**, the first step from
  #306 —
  *[@Tzeentchnet](https://github.com/Tzeentchnet)* (#319)

**Contributed: lifter and disassembler**

- **xmm `pand`/`pandn`/`por`/`pxor`/`pcmpgtd`, `movq` on xmm, and
  `fincstp`/`fdecstp` are lifted** instead of compiling to a comment. Every
  remaining comment-only SSE and x87 fallback now counts as unimplemented and
  shows under `RECOMP_UNIMPL`, so expect that report to grow —
  *[@MattSG](https://github.com/MattSG)* (#329)
- **`fcmovb`/`fcmovnb`/`fcmovbe`/`fcmovnbe` request carry tracking**, as `jcc`
  and `cmov` already did; without it they read an undeclared `_cf` —
  *[@Tzeentchnet](https://github.com/Tzeentchnet)* (#314)
- **A project can pin the x87 transcendentals.** Generated code calls
  `recomp_sin` and friends, which use the host libm unless
  `RECOMP_PORTABLE_MATH` supplies its own, so netplay and rollback get the
  same bits on every host —
  *[@NoRain211](https://github.com/NoRain211)* (#335)
- **Direct jumps that land past an inline table are resynced.** The target
  was swallowed by the table's decode and the `goto` dropped; Dead or Alive 3
  lost a whole switch case and never reached character select —
  *[@NoRain211](https://github.com/NoRain211)* (#275)
- **Decoded instructions are reused across discovery passes**: the recomp
  stage is 34-39% faster on four titles, for about 1 GB more peak memory —
  *[@NoRain211](https://github.com/NoRain211)* (#336), measured by
  *[@rtaranu](https://github.com/rtaranu)*
- **A jump table indexed from slot 1 is measured**, so MSVC's `memcpy`
  dispatch no longer ends the function at its own `jmp` —
  *[@rtaranu](https://github.com/rtaranu)* (#338)
- **Seed entries can mark an address `not_function`**, and observed seeds
  are part of the cache key, so changing either takes effect on the next run —
  *[@rtaranu](https://github.com/rtaranu)* (#339, #333)

**Contributed: tools**

- **`xiso unpack` skips disc names that would leave the output directory**
  (`../x`, `a\..\b`) —
  *[@MattSG](https://github.com/MattSG)* (#322)
- **`func_id`**: an immediate in the last instruction of `.text` is read
  (#325), a CRT name replaced by a longer signature is freed (#324), SSE chain
  stubs are not capped at 120 bytes (#327), and RenderWare IDs match any
  `RWnnActive` branch (#326) —
  *[@MattSG](https://github.com/MattSG)*
- **`rtti` reads stay inside file-backed bytes** and executable sections
  count as code (#328), and **`abi_analysis --output` takes a bare file
  name** (#323) —
  *[@MattSG](https://github.com/MattSG)*

**Contributed: tests**

- **Six regression tests stop being Windows-only.** Tests that really are
  Windows-only now report a skip on POSIX instead of failing —
  *[@dplewis](https://github.com/dplewis)* (#313)

**Maintainer**

- Utility-drive init-flag value 3 clamps to 64 KB rather than 128 KB (follow-up
  to #321), and `RECOMP_PHYS_RAM_ALIAS` gets its environment-variables row.

**Testing**

- A clean run is now **1023 passed / 1 skipped** (the skip is a POSIX-only test on Windows), up from 988, plus
  6,368 conformance vectors with no mismatches on an AMD host.

### v0.17.0 — *"Empty Promises"* (November 2026)

*Fifty-five PRs, and the thread through most of them is a call that said yes
and did nothing. `NtSetTimerEx` returned success without arming a timer, so
SSX On Tour's 60 Hz frame clock never ticked. `KeSetBasePriorityThread`
handed a guest address to the host as a thread handle, so no title's thread
priority was ever applied. `RECOMP_RASTER_THREADS` was documented and did
nothing on POSIX, and `XC_VIDEO` promised widescreen and HDTV in a half-word
XAPI never reads, so every title saw 0. Each one reported success, which is
why none of them was found by looking for errors.*

**Contributed: lifter**

- **Flags no longer vanish at a call.** A helper that answers in ZF or CF
  (`cmp eax, ecx; ret`, then `je` in the caller) lost them at the call: the
  reader got the never-assigned `_flags` fallback. #197 fixed it by publishing
  flags at every call and ret, which made generated C 32.7% larger. This
  version finds only the boundaries whose far side reads the flags: on Dead or
  Alive 2 Ultimate, 86 publish sites in 45 functions and +0.07% source. It
  replaces #197 —
  *[@NoRain211](https://github.com/NoRain211)* (#311)
- **Narrow immediates are read at the destination's width.** `adc ax, -1`
  added 0xFFFFFFFF, so the carry landed in bit 32 while CF was read from bit
  16 —
  *[@NoRain211](https://github.com/NoRain211)* (#278)
- **OF and PF have rules after `adc`, `sbb`, `neg` and shifts by one**, and
  narrow `sub` compares at its own width. `sub al, bl; jl` with al = 0x80 did
  not branch, and `jo`/`jp` after these setters read the never-taken
  `_flags`. 2,977,924 fpdiff vectors now cover every jcc and setcc after each
  setter —
  *[@NoRain211](https://github.com/NoRain211)* (#276)
- **Shift counts are masked to 5 bits, narrow `mul`/`imul` write only their
  own halves, and `fnsave`/`frstor` are lifted.** `shl al, 32` gave 0 where
  the CPU leaves 1, and `mul bl` zeroed EDX —
  *[@NoRain211](https://github.com/NoRain211)* (#277)
- **Only blocks the CFG reaches are lifted.** Inline tables after a tail jump
  decoded as instructions, and a table byte became a `jo` on `_flags` —
  *[@NoRain211](https://github.com/NoRain211)* (#279)
- **Frame-pointer-omitted EBP survives a call.** Only frame owners published
  `ebp`, so a helper reading its caller's general-purpose EBP got a stale
  value; in DOA3 a geometry helper saved a stale frame this way —
  *[@NoRain211](https://github.com/NoRain211)* (#280)
- **A lone switch arm followed by a null slot is a switch.** DOA2U's record
  lookup lifted as an indirect tail jump to an arm with no entry of its own,
  so the arm was unreachable —
  *[@NoRain211](https://github.com/NoRain211)* (#310)
- **`wbinvd` is a no-op**, not `RECOMP_UNIMPL`: guest memory is host memory —
  *[@NoRain211](https://github.com/NoRain211)* (#309)
- **`isatty` is a reserved name.** A guest function called `isatty` replaced
  libc's on Linux, and startup crashed in `log_pump_start()` —
  *[@christianbemerson](https://github.com/christianbemerson)* (#281)
- **The unimplemented-instruction report says what is emitted**: a
  `RECOMP_UNIMPL` call that can report or trap, not a "no-op comment" —
  *[@Tzeentchnet](https://github.com/Tzeentchnet)* (#299)
- **`movsx` from `bp` and `sp` is pinned by a test**; a regression there
  turns a Bink IDCT's negative values positive —
  *[@BearddOddity](https://github.com/BearddOddity)* (#244)

**Contributed: disassembler**

- **The disasm step is 5.6× faster on a large title.** v0.14.0's callback
  probes built a new decoder per gap: 46,514 probes and 25 million Capstone
  decodes on Def Jam: Fight for NY. They now share one cached decoder, and
  the step goes from 516 s to 92 s with byte-identical output (#254) —
  *[@vyanhursky](https://github.com/vyanhursky)* (#255)
- **The gap sweep leaves alias bodies whole.** v0.16.0's past-padding sweep
  saw a vtable-only method's body as a gap and cut it at one of its own switch
  arms; three of four arms fell outside, and the dispatch missed at run time
  with the frame still on the stack. Out-of-line loop tails turned each `jcc`
  into a call the same way —
  *[@apexJCL](https://github.com/apexJCL)* (#262)

**Contributed: kernel**

- **`NtSetTimerEx` arms the timer**, and synchronization timers auto-reset.
  It returned success and did nothing, so SSX On Tour's frame clock never
  ticked: its "Saving..." screen waited forever and the intro movie stayed on
  its first frame. The POSIX shim now honours the period too —
  *[@Raajik](https://github.com/Raajik)* (#265)
- **`Ke{Set,Query}BasePriorityThread` act on the host thread.** They passed
  the guest object's address as a Windows `HANDLE`, so every call failed and
  no priority was ever applied. Found on Kung Fu Chaos —
  *[@maxiumpro](https://github.com/maxiumpro)* (#267)
- **POSIX HANDLEs are table indices, not object pointers.**
  `KeWaitForSingleObject` casts a guest KEVENT to a handle, and POSIX locked a
  mutex inside guest memory: Burnout 3 faulted there before its title screen.
  A bad handle now fails as on Win32, an invalid one in a multiple-object wait
  fails instead of timing out forever, and five path calls normalise
  separators. Three regressions now run off Windows —
  *[@dplewis](https://github.com/dplewis)* (#241)
- **The bare `\Device\CdRom0` opens**, for a title querying the volume
  itself; it failed with "path not found" —
  *[@MattSG](https://github.com/MattSG)* (#291)
- **`NtCreateFile` opens an existing directory** when the title passes
  neither directory flag, as NT does; Win32 refused it with access denied —
  *[@MattSG](https://github.com/MattSG)* (#292)
- **DVD SCSI pass-through answers every command.** Only MODE SENSE did; the
  rest reported success while the title read whatever its heap held in
  `DataBuffer`. They now report GOOD with zeroed data —
  *[@MattSG](https://github.com/MattSG)* (#294)
- **`recomp_diff`**, a register checkpoint ring and a trace-event ring with an
  address filter, dumped in the layout `tools.diff` reads —
  *[@MattSG](https://github.com/MattSG)* (#302, #303)
- **Extra thunks must be valid ordinals.** Any high-bit word near the thunk
  table was rewritten as a kernel import —
  *[@Tzeentchnet](https://github.com/Tzeentchnet)* (#297)
- **`RECOMP_VBLANK=0` and empty mean off.** With the dispatch gate on, `0`
  quietly gave the paced schedule, the opposite of what it asked for. **This
  changes behaviour:** anyone who set `RECOMP_VBLANK=0` to get vblanks should
  use `1`. The POSIX open-file limit is also raised: a Finder-launched macOS
  title failed its ~247th open and carried on with `INVALID_HANDLE_VALUE` —
  *[@apexJCL](https://github.com/apexJCL)* (#263)
- **`RECOMP_CS_MODE=guest`** runs critical sections in the guest's own bytes,
  split from #222 with the review's three notes fixed —
  *[@LeandroSSB](https://github.com/LeandroSSB)* (#260)
- **File names match ignoring case on POSIX**, as the Xbox file systems do —
  *[@BearddOddity](https://github.com/BearddOddity)* (#248)
- **Truncating a read-only handle is denied** instead of reaching the host —
  *[@BearddOddity](https://github.com/BearddOddity)* (#245)
- **Every file delete is logged**, and **`RECOMP_WAIT_LOG`** reports long or
  timed-out waits —
  *[@BearddOddity](https://github.com/BearddOddity)* (#246, #247)

**Contributed: devices, audio and video**

- **Trapped MMIO on Linux x86-64.** #191 decoded faults only on arm64, so a
  title there saw no USB controller and no APU. Otogi now boots with both —
  *[@sigods](https://github.com/sigods)* (#252)
- **A named heap page is RAM only for the named block.** Def Jam's mix buffer
  shared a page with a named heap block, so its last 28 frames played stray
  RAM on every lap: 386-422 clicks in 330 s, now 1 —
  *[@vyanhursky](https://github.com/vyanhursky)* (#261)
- **The APU holds its frame while DirectSound restarts the sequencer.** Each
  43 ms sample-limit restart left a one-slice hole of silence: about 1,300 in
  Def Jam's 330 s opening, now 1 —
  *[@vyanhursky](https://github.com/vyanhursky)* (#264)
- **Mono HRTF voices keep their two channels**; the filtered left was copied
  to both —
  *[@Tzeentchnet](https://github.com/Tzeentchnet)* (#298)
- **`RECOMP_RASTER_THREADS` works on POSIX**, where it was documented and
  silently did nothing: 110 → 278 Mpx/s on four threads on an M4 —
  *[@dplewis](https://github.com/dplewis)* (#242)
- **Vertex programs are decoded once per upload** (420 → 215 ns a vertex
  under MSVC), **transform constants skip the general dispatch** (7.1 → 2.3
  ns a word), and **combiner shaders compile once per HLSL text**: one Def Jam
  scene had 212 states but 10 texts —
  *[@vyanhursky](https://github.com/vyanhursky)* (#272, #273, #274)
- **`RECOMP_TEX_BILINEAR` and `RECOMP_TEX_ANISO`**, opt-in filtering in the
  CPU rasteriser, and **`RECOMP_STRIP_ALT_WINDING`**, which keeps a strip's
  winding as hardware does —
  *[@BearddOddity](https://github.com/BearddOddity)* (#253, #249)
- **Framebuffer snapshots are locked**; two quick flips could reuse a buffer
  mid-copy and tear it —
  *[@Tzeentchnet](https://github.com/Tzeentchnet)* (#300)
- **Backends can read back before the frame snapshot**, so a dump no longer
  shows the previous frame —
  *[@Tzeentchnet](https://github.com/Tzeentchnet)* (#285)
- **SDL controllers hotplug.** One connected after start could never fill a
  port —
  *[@Tzeentchnet](https://github.com/Tzeentchnet)* (#305)
- **`RECOMP_FULLSCREEN` works in the SDL presenter** —
  *[@christianbemerson](https://github.com/christianbemerson)* (#282)
- **`PMADDWD`'s overflow is defined** in the scalar helper —
  *[@Tzeentchnet](https://github.com/Tzeentchnet)* (#284)
- **The MMX and SSE float helpers use intrinsics** on x86-64, checked against
  the scalar reference over 3.39 M comparisons —
  *[@LeandroSSB](https://github.com/LeandroSSB)* (#258)

**Contributed: tools, build and docs**

- **`tools.diff`, `tools.diff.fuzz`, its record decoders, `tools.capture`,
  `tools.provenance` and `tools.resolve`**: compare oracle and recompiled
  traces, fuzz an adapter against Unicorn, build a local replay case from an
  XBE, trace where a register's value came from, and map a guest VA to its
  function —
  *[@MattSG](https://github.com/MattSG)* (#288, #295, #296, #293, #290, #289)
- **The conformance suite finds Visual Studio 18.** It looked only under
  `2022`, and on newer installs the compiled tests skipped silently —
  *[@BearddOddity](https://github.com/BearddOddity)* (#250)
- **Every `RECOMP_*` switch on one page**,
  `docs/runtime/environment-variables.md`; 51 were undocumented —
  *[@BearddOddity](https://github.com/BearddOddity)* (#251)
- **`XBOXRECOMP_BUILD_D3D8=OFF`** lets an embedding project skip the bundled
  D3D8 layer and its libepoxy dependency —
  *[@Tzeentchnet](https://github.com/Tzeentchnet)* (#304)
- **The MMX integer test builds on ARM64** and reports a skip as a skip,
  not a pass —
  *[@Tzeentchnet](https://github.com/Tzeentchnet)* (#283)
- **"Projects Using This Toolkit" is a table of ports**, community ports
  included —
  *[@vyanhursky](https://github.com/vyanhursky)* (#256), with Kung Fu Chaos
  added —
  *[@maxiumpro](https://github.com/maxiumpro)* (#271)

**Maintainer**

- **`XC_VIDEO` flags are the raw high-word EEPROM bits.** XAPI reads
  `raw >> 16 & 0x5F`, so the low-half-word "widescreen | HDTV" reached every
  title as 0. Titles now see NTSC 4:3 480i at 60 Hz, the modes they saw
  before. Reported, with the bit layout and its sources, by
  *[@Tzeentchnet](https://github.com/Tzeentchnet)* (#301)
- At merge: #241 gained a `sys/stat.h` include for Linux, and #258's
  `XBOXRECOMP_BUILD_TESTS` defaults on only in a top-level build. The
  environment-variables page lists this release's new switches.

**Held**, with reasons on each PR:
- #275, which needs a rebase over #279.
- #266, #268, #269 and #270, competing APU and heap designs.
- #286, still a draft; #308, to be split.
- #222, #231 and #209, as before.

**Testing**

- A clean run is now **988 passed / 1 skipped** (the skip is a POSIX-only test on Windows), up from 936, plus
  6,368 conformance vectors with no mismatches on an AMD host.

### v0.16.0 — *"Small Print"* (October 2026)

*Four PRs, every one about a few bytes the tools read past or read too wide.
A `push cx` moved the stack by four bytes where the CPU moves it by two. An
MSVC byte index table, `00 02 02 00`, was read as one more dword arm of the
switch in front of it. Functions behind `nop` padding went unnoticed because
only `int3` counted as padding. And a save file opened by its bare name,
`Data.ssx`, lost the directory handle that said where it lived. Each was
small, and each stopped a game: Jet Set Radio Future's attract demo, SSX 3's
saves on Linux, and Panzer Dragoon Orta's first boot.*

**Contributed: disassembler**

- **Vtable methods that never reach a `ret` inside their own gap are found.**
  The closed-body proof refused 103 of JSRF's methods. They were guarded vcall
  tails (`test eax, eax ; je done ; … ; jmp [eax+N]`), dispatchers whose
  switch arms are other methods, and error paths that leave by a direct `jmp`
  to a helper nobody had found yet. A body may now close through an indirect
  tail via memory, through a proven entry, or through a direct branch whose
  destination is proven the same way in its own gap, eight levels deep. A
  byte index table is never taken as an entry: v0.15.0 had accepted eight
  such data words as functions. A measured jump table also stops in front of
  the byte table packed after it. On JSRF, 111 of the 113 methods are now
  entries, up from 10, and the attract demo's three are all found —
  *[@nworkers](https://github.com/nworkers)* (#236)

**Contributed: kernel**

- **The POSIX file backend opens names relative to a `RootDirectory`
  handle**, as the Win32 backend already did. XAPI's save code opens the save
  directory, then each file in it by its bare name. On Linux, overwriting an
  SSX 3 save failed with "Unable to save" (`STATUS_OBJECT_PATH_NOT_FOUND`).
  `NtCreateFile`, `NtOpenFile`, `NtDeleteFile` and
  `NtQueryFullAttributesFile` all take the join. A new cross-platform test,
  `tests/kernel_file_relative`, covers it —
  *[@bertibertig](https://github.com/bertibertig)* (#237)

**Maintainer: found by Panzer Dragoon Orta**

- **16-bit `push` and `pop` move esp by 2.** `pop cx` emitted `POP32(esp,
  cx)`, which did not compile. `push cx` compiled but pushed four bytes,
  leaving the stack two bytes off. A pop to memory now writes after the
  increment, as x86 does —
  *[@sp00nznet](https://github.com/sp00nznet)* (#238)
- **Functions past `nop` padding are gap functions.** `_pass_cc_boundaries`
  only knew `int3` padding, so Orta's COM forwarders, reached only through
  vtables, went unfound, and the first one called at boot was an unresolved
  indirect call. The gap pass now sweeps the addresses past padding first,
  then the ones straight after a `ret`. Doing both in one sweep split a
  forwarder's own error return off as a function. On Orta: 17,764 → 17,933
  functions, unresolved call stubs 71 → 41, and it boots to the SEGA and
  Smilebit logos —
  *[@sp00nznet](https://github.com/sp00nznet)* (#239)

**Testing**

- [@dplewis](https://github.com/dplewis) ran a fresh macOS install of
  v0.15.0: Burnout 3 boots through the EA, Criterion and RenderWare logos to
  its title screen, with the keyboard working (#19).
- `tests/kernel_file_relative` and `tests/kernel_file_status` build and pass
  under MSVC x64 and on Linux (WSL, GCC 14).
- **Half-Life 2, regenerated and rebuilt on this release.** It finds 51,114
  functions (51,104 before), lifts every one, reaches its title screen, and
  runs 90 s with no faults and no unresolved indirect calls. MSVC pads with
  `int3`, so #239 finds little there, as expected.
- A clean run is now **936 passed / 0 skipped**, up from 916, plus 6,368
  conformance vectors with no mismatches on an AMD host.

**Known issue**

- Burnout 3 (sp00nznet/burnout3) built against `main` stops before its first
  draw. The break is somewhere in `afeb69f..fb09636`, before v0.15.0, and is
  being bisected; `burnout3` pins `afeb69f` until then (#240).

### v0.15.0 — *"Second Reading"* (October 2026)

*Twenty-four PRs from six people, plus one bug report. Much of what is fixed
here was caught because contributors read and ran each other's work before it
merged. [@apexJCL](https://github.com/apexJCL) tested
[@koenhendriks](https://github.com/koenhendriks)'s SSX 3 PRs on Burnout 3 and
BLiNX 2 and found three things. A DVD region had landed in MiscFlags. With
vsync off the present spun a core at 8,500 loops a second. A clipped vertex
could come out with w ≤ 0. [@vyanhursky](https://github.com/vyanhursky)'s
Def Jam test notes found an interrupt snapshot that dropped* `g_eflags`*. A
Darkwatch bring-up sent a measured report, a patch and a watchdog dump. Even
the test oracle needed checking: the new x87 trig model matches the Xbox's
Pentium III, and an AMD test machine disagreed with it, correctly. Everything
below was looked at twice.*

**Contributed: lifter, recompiler and disassembler**

- **Lifter accuracy and discovery past switch tables.** The changes:
  - `movsx r32, bp/sp` used to zero-extend; it now sign-extends.
  - `pushfd`/`popfd` go through a `g_eflags` image, with OF and PF rebuilt
    from `cmp`, `sub`, `add` and the logic ops. `cmp al, bl; pushfd` with
    -128 - 1 had pushed OF clear.
  - `cpuid` answers as the P3.
  - x87 trig reduces with the 66-bit pi the hardware uses.
  - `pop esp` leaves esp at the popped value.
  - MSVC offset frames own their frame.
  - `RECOMP_STUB_LOG=1` names each unresolved stub the first time it runs.
  - Code sections are decoded to their virtual end.
  - Functions after an embedded switch table are found.

  *[@apexJCL](https://github.com/apexJCL)* (#186)
- **An unresolved target inside a function enters that function.**
  `--entry-stubs` re-emits the containing function from the target instead of
  returning at once. It's opt-in, because each target gets a full copy.
  Shared epilogues get a stub that pops their registers —
  *[@koenhendriks](https://github.com/koenhendriks)* (#207)
- **XDK register constants no longer cut `.text` functions.** With
  `--skip-library-immediates`, an immediate in a library section (D3D's NV2A
  constants, which can equal `.text` addresses) never starts a function.
  Found on NFSU1, where it split a switch —
  *[@kaskabayev](https://github.com/kaskabayev)* (#234)

**Contributed: kernel, interrupts and timing**

- **Interrupts, DPCs and pacing**, every part behind a switch that is off by
  default:
  - `RECOMP_DISPATCH_GATE=1`: a one-CPU DISPATCH gate, with DPCs at the raise
    and interrupts at safe points.
  - `RECOMP_VBLANK=paced`: a 60 Hz vblank schedule with an ack thread.
  - `RECOMP_FLIP_PACING=1`: flips held to the guest's vblank (on by default with `RECOMP_DETERMINISTIC=1`).
  - `RECOMP_GUEST_CPUS=<n>`: guest threads pinned to fewer cores.
  - The lifter's `--back-edge-yield`: loop checks for the guest CPU
    scheduler.

  `RECOMP_GUEST_LOCK=1` used to be a plain critical section and is now the
  quantum/hand-off scheduler. With nothing set, the runtime and the generated
  code behave as in v0.14.0 —
  *[@apexJCL](https://github.com/apexJCL)* (#192)
- **The host time zone reaches the title.** `XC_MAX_OS` and the single
  time-zone queries return the host's bias, names and daylight dates instead
  of zeroes, so saves stop being stamped UTC —
  *[@koenhendriks](https://github.com/koenhendriks)* (#216)
- **`Partition1\CACHE` goes to `<save_dir>/TitleCache`.** It used to go into
  the game directory: every run wrote into the extracted game files, and all
  save directories shared one cache —
  *[@apexJCL](https://github.com/apexJCL)* (#206)

**Contributed: graphics, video and audio**

- **Pushbuffer executor:**
  - Attributes with no array read their current value. SSX 3's front end had
    collapsed onto the viewport offset.
  - `SET_FOG_PLANE` and `SET_EYE_POSITION` reach c[57] and c[56].
  - The oD0/oD1 colour outputs are clamped.
  - Mirror and border addressing are implemented.

  *[@koenhendriks](https://github.com/koenhendriks)* (#210)
- **Clipping happens in clip space, and at the near plane.** It used to
  happen after the viewport scale, which is a constant the title owns —
  *[@koenhendriks](https://github.com/koenhendriks)* (#211)
- **Render to texture and `CLEAR_RECT`.** Swizzled colour surfaces are
  written in Morton order, so SSX 3's shadow maps sample correctly. A clear
  covers the clear rect alone, as xemu does —
  *[@koenhendriks](https://github.com/koenhendriks)* (#212)
- **A scalable Windows window, fullscreen, and an opt-in D3D11 presenter**
  (`RECOMP_D3D_PRESENT=1`, `RECOMP_PRESENT_VSYNC`). Closing the window exits
  through the exit hook —
  *[@koenhendriks](https://github.com/koenhendriks)* (#215)
- **PVIDEO overlay scanout.** Bink's Xbox player draws through the NV2A
  overlay, so movies never appeared. The YUY2 overlay is now drawn over the
  framebuffer at its scale and colour key, and STOP clears the pending banks
  the title waits on —
  *[@MattSG](https://github.com/MattSG)* (#220)
- **Voice processor fixes:**
  - ADPCM reads used to overrun the decode buffers; they now stay inside
    them.
  - VOICE_LOCK locks one voice, instead of waiting for a whole frame of
    mixing.
  - Volume changes ramp across a frame.
  - HRTF is on, as in xemu; `RECOMP_APU_HRTF=0` turns it off.

  *[@MattSG](https://github.com/MattSG)* (#217)

**Contributed: input and platform**

- **Portable controller mapping rules:**
  - named bindings and a text format for them;
  - remapping;
  - radial deadzones and trigger thresholds;
  - merge rules.

  They're built on #191's key table, and `RECOMP_KEYBOARD` is the first
  adopter, byte for byte the same as v0.14.0 —
  *[@vyanhursky](https://github.com/vyanhursky)* (#203)
- **Four root-hub ports, and the first pad on controller port 1.** The pad
  used to arrive as player 3, so a title that reads only slot 0 saw no
  controller. `RECOMP_USB_PORT=0` / `RECOMP_USB_NDP=2` bring back the old
  layout —
  *[@koenhendriks](https://github.com/koenhendriks)* (#214)
- **Rumble.** The XID output report is forwarded to the host pad;
  `RECOMP_RUMBLE=0` turns it off —
  *[@koenhendriks](https://github.com/koenhendriks)* (#213)
- **mingw-built exes start on stock Windows.** They link `xinput1_4` instead
  of the redistributable's `xinput1_3` —
  *[@apexJCL](https://github.com/apexJCL)* (#221)
- **NOTICE lists the xemu-derived NV2A core, NV2A state and APU API
  headers** — *[@kaskabayev](https://github.com/kaskabayev)* (#233)

**From the Darkwatch report**
(*[@ranzo312-cyber](https://github.com/ranzo312-cyber)*, #127)

- **In-thread guest callbacks give the caller its registers back.** APCs,
  inline DPCs, `NtUserIoApcDispatcher` and `KeSynchronizeExecution` run guest
  code inside the kernel call. The loader resumed with an APC's RDTSC value
  in esi and faulted.
- **`RECOMP_CONTIG_AVOID_IMAGE=1` keeps contiguous blocks out of the image's
  pages.** In this runtime one physical number can name both the window and
  the image, and the pad never enumerated because XPP's descriptors resolved
  to the wrong one. It's opt-in, because it moves every block (#235).
- **`lahf` after `add` emitted `_cf` undeclared.** #186 had the same fix;
  the report's tests are kept.

**Found by rebuilding real titles (maintainer)**

- **Three v0.14.0 regressions, found by rebuilding Half-Life 2**, which no
  test had caught:
  - `lock xadd` didn't compile.
  - Code after int3 padding had to probe as code, so `mov eax, N; call
    __chkstk` frames vanished and the game segfaulted at boot.
  - This-adjusting vcall thunks vanished.

  HL2 now reaches its title screen (#224).
- **Fallout: Brotherhood of Steel:**
  - File I/O APCs left esp 12 bytes high, and can now be deferred to the next
    alertable wait (#226).
  - Code-section gaps are scanned for function-pointer tables, skipping
    switch tables; D3D's render-state handlers had no body (#227).
  - A batch's triangles rasterise together on the worker pool. The first
    level went from 5.5 fps, with the workers idle (#228).
  - The per-kick `DMA_PUT` line only prints under `RECOMP_NV2A_TRACE` (#230).
  - `conformance --xbe` builds on titles with untranslated instructions
    (#229).

**Follow-ups made while merging**

- **Conformance and fpdiff on AMD hosts.** Both use the host CPU as the
  oracle, and only Intel's x87 reduces like the P3. On AMD the trig rows
  with pi/4 < |x| < 2^63 are dropped; `tests/x87_trig` checks them against
  the model everywhere.
- **`g_eflags` in the IRQ snapshot**, the point #186 and #192 met at.
  `guest_cpu` and `vblank_ack` raise the timer resolution, because at
  Windows' default 15.6 ms tick they failed natively.
- **`XC_MAX_OS`'s layout.** It's 0x60 bytes, DVD region at 0x5C, and a short
  buffer gets `STATUS_BUFFER_TOO_SMALL`.
- **Present pacing.** It's paced only when vsync is on.
- **A clipped vertex sits exactly on its plane.**
- **`CLEAR_RECT`** needs both halves, and swizzled writes stay inside
  `1<<log`.
- **ADPCM buffers** hold every block count the 5-bit field can name, so a
  stream voice is never refused and left hanging.
- **The input layer:** both Shifts are released on `VK_SHIFT`.
- **`xbox_video` links `xbox_nv2a`.** #220's overlay scanout calls into
  `nv2a_mmio_hook.c`, and a game that links the libraries one by one (HL2)
  failed to link. The Half-Life 2 rebuild caught it.

**Held** for the next round, with reviews posted:
- #222, Black bring-up 2. Its shadow and critical-section caches tear.
- #231, the pipelined rasteriser. It needs a rebase over the NV2A PRs above.
- #197, the flags carried across calls. It is still waiting on its
  size-cost rework.
- #209, timing. It is ready to rebase now that #192 is in.

**Testing**

- Every `tests/*` project builds and passes under MSVC except the POSIX-only
  ones and `d3d8_smoke`, as before, and #221's `input_xinput_imports`, which
  needs mingw.
- On Linux (WSL, GCC 14) the runtime builds, and every `tests/*` project that
  targets POSIX builds and passes. The five Win32-only tests still don't build
  there, as before, and the new `kernel_io_apc` is Windows-only and says so at
  configure.
- **Half-Life 2, regenerated and rebuilt on this release.** It found 51,104
  functions (48,884 before), reaches its title screen as v0.14.0 with #224
  did, and runs 90 s with no faults and no unresolved indirect calls.
- A clean run is now **916 passed / 0 skipped**, up from 812, plus 6,368
  conformance vectors with no mismatches on an AMD host, up from 6,351.

### v0.14.0 — *"Other Machines"* (October 2026)

*Twenty-two contributed PRs from six people, and almost none of it was found on the
machines or games this toolkit was built on. The runtime now runs on macOS
and Linux, arm64 included, because a contributor ran BLiNX 2 and Burnout 3 on a
Mac and a Steam Deck. On Jet Set Radio Future,* `lock xadd` *had no flags, so
every COM* `Release` *freed its object twice. Dead or Alive 3 hands its engine
callbacks the disassembler never saw. A Def Jam port on Apple Silicon checked
the Darwin mapping fix against its own regression suite before approving it.
On Black, DirectSound waited forever for an interrupt the APU never raised.
Most of these bugs live in shared code and would have reached any title. They
were found on other people's machines.*

> **This fork** (`posix-host/portability`) differs from v0.14.0 in a few
> places. The pushbuffer executor is the fork's own (a CPU rasteriser, D3D11
> and Metal behind `nv2a_pb_state.h`), so #162's fixed-function T&L,
> anti-aliased surfaces, render back ends and `RECOMP_PB_WALK=dma` are not in
> it, nor is `RECOMP_VSH_DUMP`. `RECOMP_MKB` is not in it either: the fork's
> keyboard and mouse layer covers the same ground on every host. Windows
> always reserves the guest window as one placeholder (there is no
> `RECOMP_WIN_PLACEHOLDER`), freed contiguous memory is always reused, and
> every knob is read through `recomp_env` (the missing-file report is
> `RECOMP_TRACE=missing`; `RECOMP_MISSING_FILES` and
> `RECOMP_MISSING_FILES_LIST` still work as old names).

**Contributed: lifter and recompiler**

- **`lock xadd` had no flags**, so `InterlockedDecrement; jne` never branched,
  every COM `Release` destroyed its object, and the double free corrupted the
  heap's free list. `FCMOVcc` was a comment, so MSVC's float min/max never
  moved. MXCSR is now modelled: `stmxcsr` stored nothing, and
  `cvtss2si`/`cvtsd2si` now round by its RC field instead of the host's —
  *[@nworkers](https://github.com/nworkers)* (#198)
- **x87 and SSE forms that lifted to the wrong value**: `sahf`, the `fcomi`
  family, tbyte loads and stores, `ficom`, the trig 2^63 limit, partial `fprem`,
  `fscale`/`f2xm1`/`fyl2xp1`, `cvtss2si` rounding, `rcpss`/`rsqrtss` estimates
  and SSE2 scalar double lanes. All of them were found with `tools/recomp/fpdiff.py`,
  which runs a snippet lifted and on the CPU and compares the two —
  *[@NoRain211](https://github.com/NoRain211)* (#183)
- **COMISD/UCOMISD read the float lane**, so 1.0 and 2.0 as doubles could
  compare equal —
  *[@vyanhursky](https://github.com/vyanhursky)* (#178)
- **Parity `setcc`/`cmovcc` readers**, including the `pe`/`po` spellings, read
  their bit after a known flag producer —
  *[@vyanhursky](https://github.com/vyanhursky)* (#180)
- **FPREM/FPREM1 report completion**: C2 is clear after a full reduction, so
  a CRT `fmod` loop that polls it terminates. Also covered by #183's
  `recomp_fprem`; its two conformance cases are kept —
  *[@vyanhursky](https://github.com/vyanhursky)* (#177)
- **`in`/`out` lift to runtime port I/O.** They were `RECOMP_UNIMPL`, so `in al, dx`
  left AL unchanged. The video encoder's field pin at 0x80C0, which D3D's vblank
  ISR polls, is modelled; every other port reads 0 and logs once. Takes effect
  on regeneration —
  *[@apexJCL](https://github.com/apexJCL)* (#194)
- **`neg` negates in unsigned arithmetic.** `(uint32_t)(-(int32_t)v)` is
  undefined for 0x80000000, and clang -O2 miscompiled it. Found when #179 ran
  the fixtures at -O2.

**Contributed: function discovery**

- **Game callbacks static discovery missed.** DOA3's callbacks sit outside every
  bounded table, or in gaps of unlisted code. They are now recovered from
  reachable immediates and tail branches, and a weak immediate must start on a
  code boundary. That rule rejects every false start review found on
  Wreckless —
  *[@NoRain211](https://github.com/NoRain211)* (#176)
- **Callbacks and tails the disassembler missed.** A closed-CFG proof replaces
  the instruction budget, late table aliases join the tail closure, and
  out-of-phase sweep bytes realign on seeds. Each fix cleared a stop the runtime
  hit on DOA3. On Wreckless it also drops 129 junk starts —
  *[@NoRain211](https://github.com/NoRain211)* (#182)
- **Branches out of alias bodies into gaps**: a vtable-only dispatcher branched
  past its own `ret` into bytes nothing claimed, and each call came back 12
  bytes short on the stack —
  *[@nworkers](https://github.com/nworkers)* (#199)

**Contributed: macOS, Linux and arm64 hosts**

- **Devices on POSIX hosts.** Trapped MMIO on arm64 is decoded from the faulting
  instruction, and one fault dispatcher serves the APU, AC'97 and OHCI. There is
  an SDL2 framebuffer window and audio device (`RECOMP_FB_WINDOW`), and one
  keyboard table and Xbox map for every host. **On Windows the keyboard map
  changes**: X/Y move to C/V and the left stick is on WASD —
  *[@apexJCL](https://github.com/apexJCL)* (#191)
- **Memory layout and POSIX fixes.** The toolkit region, stack and heap sit above
  the highest section, so a large image's `.data` is no longer overlapped, and
  every section loads. The contiguous arena became a page allocator that honours
  `MmAllocateContiguousMemoryEx`'s range: D3D's request for the low 16 MB
  failed once the bump pointer passed it. `RECOMP_WIN_PLACEHOLDER` (opt-in)
  reserves the 4 GB guest window as one placeholder, which keeps the aperture
  mappable under Proton —
  *[@apexJCL](https://github.com/apexJCL)* (#189)
- **A failed fixed view on Darwin leaked its placeholder**, and every later view
  at that address was refused —
  *[@apexJCL](https://github.com/apexJCL)* (#185), tested on a Def Jam port by
  *[@vyanhursky](https://github.com/vyanhursky)*
- **`tests/proton_run.sh`** runs mingw-built Windows tests under Proton as
  ctest's emulator —
  *[@apexJCL](https://github.com/apexJCL)* (#187)

**Contributed: kernel and APU**

- **Kernel objects and files.** Worker threads get a guest thread object, with
  TLS sized from `TlsDataSize`. The other changes:
  - FATX overwrite and rename;
  - partition images on POSIX, without which XAPI's utility-drive mount fails;
  - `NtFreeVirtualMemory` answers in guest terms;
  - a missing game file is reported once by name (`RECOMP_MISSING_FILES`);
  - POSIX `NtClose` drops a handle's directory search, which
    *[@vyanhursky](https://github.com/vyanhursky)* also found (#201).

  *[@apexJCL](https://github.com/apexJCL)* (#190)
- **Guest-built events in multiple-object waits.** A KEVENT the title built by
  writing its header now resolves in `KeWaitForMultipleObjects`, as it already
  did for a single wait —
  *[@vyanhursky](https://github.com/vyanhursky)* (#181)
- **The APU.** Physical addresses above 64 MB were folded into the low 64 MB.
  Voices are resampled by pitch: 44.1 kHz material had played 8.8% fast. The
  trapped front end takes one trap at a time, output is paced by the device,
  and FETINTSTS is latched once per trap. **The DSP doorbell ack is now found
  from GPSADDR by default** (`RECOMP_APU_DSP_ACK=auto`); an explicit address,
  or `0`/`off`, still overrides —
  *[@apexJCL](https://github.com/apexJCL)* (#193)
- **Diagnostics for audio reports**, all off by default:
  - `RECOMP_AUDIO_WAV` writes exactly what the device is given, and the file
    stays valid however the run ends;
  - `RECOMP_AUDIO_HOST` lines up host starvation with that file;
  - `RECOMP_APU_TRACE` adds per-voice statistics, `RECOMP_APU_SOLO` mixes one
    voice, and `RECOMP_APU_RING` finds a streamed ring replaying a stale lap.

  *[@apexJCL](https://github.com/apexJCL)* (#195)
- **The sequencer's sample-limit interrupt.** DirectSound programs SSL and
  waits for ISTS bit 3. Without it, Black re-ran its audio setup forever.
  XGSCNT is now a 48 kHz sample counter, not the host clock divided by 100 —
  *[@LeandroSSB](https://github.com/LeandroSSB)* (#205)

**Contributed: graphics**

- **The pushbuffer executor.** It adds fixed-function transform and lighting,
  anti-aliased surfaces, render back ends, bounds on every vertex fetch and
  surface write, and statics allocated on first use. The DMA-style walk is
  opt-in (`RECOMP_PB_WALK=dma`): with it, D3D's fence wait sleeps on a
  software-method interrupt the runtime doesn't raise yet —
  *[@BearddOddity](https://github.com/BearddOddity)* (#162)
- **`oPos.w == 0` vertices were dropped as behind the eye.** A program that writes
  screen-space x/y/z itself leaves w at 0, so menus and loading screens drew
  nothing on the executor path. They now draw with w = 1 —
  *[@apexJCL](https://github.com/apexJCL)* (#188). Found independently on
  Black by *[@soldieg](https://github.com/soldieg)* (#127) and
  *[@LeandroSSB](https://github.com/LeandroSSB)* (#205), whose frontend went
  from 0 pixels to its boot scene at 42 fps.
- **Vertex-constant tracing under `RECOMP_VSH_DUMP`** shows every constant
  load, the values it completes and the writes dropped past the end of the
  file —
  *[@LeandroSSB](https://github.com/LeandroSSB)* (#205)

**Contributed: input**

- **A mouse and keyboard pad** (`RECOMP_MKB`, Windows, off by default):
  raw-input mouse movement becomes stick deflection, WASD and buttons merge on
  top of a real pad or stand in for a missing one, and F9 toggles capture —
  *[@LeandroSSB](https://github.com/LeandroSSB)* (#205)

**Contributed: tests**

- **The C fixtures run under MSVC**: 25 tests that skipped on a
  Visual Studio-only machine now execute, and a missing compiler is a real
  skip instead of a silent pass —
  *[@vyanhursky](https://github.com/vyanhursky)* (#179)
- **A standalone POSIX directory-search fixture**: 300 abandoned searches,
  live searches running side by side, restart, and mixed closes. #190 carries
  the same fix —
  *[@vyanhursky](https://github.com/vyanhursky)* (#201)

**Maintenance**

- **Linux builds again**: the platform library links libm, `xbox_memory_layout.c`
  defines `_GNU_SOURCE` for `dladdr`, the SDL window answers #162's AA hook, and
  GNU ld links the umbrella's archives as a group (the APU and kernel call each
  other).

**Things that move.** #189 moves contiguous allocations, so an address you
hard-coded from an earlier run, such as an explicit `RECOMP_APU_DSP_ACK`, may
be stale; the new `auto` default exists for exactly that. #189 also makes
`XBOX_STACK_BASE` and its neighbours runtime variables, so glue that used them
in a `case` label or a static initialiser won't compile. Neither generated code
nor the template does. #205 changes what an XGSCNT read returns, from host
time to the sequencer's sample count, for every title that reads it.

**Held, with the reasons on each PR:**
- **#186** (lifter and disasm, apexJCL): overlaps #182, #183 and #198 (and the
  held #197) in 21 places, where the two sides model the same instructions differently. It
  needs a rebase that keeps what only it has.
- **#192** (interrupts and pacing): its default-on DISPATCH gate and flip hold
  have an untraced Burnout 3 boot hang on the latest heads.
- **#197** (integer flags across calls): publishes EFLAGS before every call and
  `ret`, which makes Wreckless's generated source 32% larger to serve 5
  readers.
- **#200** (late tail jumps): its new passes walk measured ranges, so they take
  data after a tail `jmp` that #182's reachability rule excludes.
- **#203** (input mapping library): a second key table beside #191's.
- Drafts #196 and #184 (the index of apexJCL's fork) are not up for merge.

Checked on native Windows (MSVC x64):
- Wreckless (DSTEAL_JP), built against this runtime before #195 and #205
  merged, reaches the same point as on v0.13.1: 87 assets, the LOGO1 intro, then the known WMV decoder stall, with
  no faults.
- With `RECOMP_APU_DSP_ACK` unset, `auto` finds the doorbell at its new
  physical address `0x00474810`. The old explicit `0x80478810` now stalls
  DirectSound init: the "things that move" above, in practice.
- New on Windows: the paced audio device logs `[XA2] underrun` lines. Nothing
  in the runtime calls `timeBeginPeriod`, so its 1 ms waits take about 15 ms.
- Every `tests/*` project builds and passes under MSVC except the POSIX-only
  ones and `d3d8_smoke`, as before.

Checked on Linux (WSL, GCC 14): the runtime builds, and every `tests/*` project
that targets POSIX builds and passes. Five Win32-only tests don't build there,
as before.

A clean run is now **812 passed / 0 skipped**, up from 641, plus 6,351
conformance vectors with no mismatches, up from 5,843.

### v0.13.1 — *"Cut Short"* (October 2026)

*Three fixes from one contributor, all about where a function ends. A CRT*
`memcpy` *ended at its own jump table, leaving the arms after it with no owner.
A run of alias entries in a gap each claimed the whole gap. A wrapped body's
rename carried every call with it, past the wrapper meant to intercept them.
Each one compiles, links and runs; the first two lift the wrong bytes, and the
third runs the right bytes without the code the project wrote to go around them.*

- **Arms that follow their inline jump table** are lifted inside the function:
  it is extended over its tables when every path stays in range, instead of
  dispatching to an address with no body —
  *[@NoRain211](https://github.com/NoRain211)* (#173)
- **Gap aliases stay inside their gap**: each ends after its own body, within
  its section's file-backed bytes, rather than at the next start measured before
  the other aliases existed. On DOA3 that is 1.58M → 1.28M lines of C —
  *[@NoRain211](https://github.com/NoRain211)* (#174)
- **Calls reach a wrapped function's wrapper**: direct calls, tail jumps and the
  dispatch table go to `recomp_manual.c`'s `sub_X`, and the `sub_X_gen` body it
  calls is always emitted —
  *[@NoRain211](https://github.com/NoRain211)* (#175)

**Held:** #176 (static callback recovery) accepts plain constants that land
mid-function in unlisted code as function entries; on Wreckless one of them is
data lifted as code. #162 (the pushbuffer executor, rebased) has a walk that
can run past `PUT` and an unbounded 32-bit vertex index. Both are back with
their authors.

Checked on Wreckless (DSTEAL_JP): regenerated with 0 failures, the only change
to the function set is four jump-table arms now lifted as labels, and the boot
reaches the same point as on v0.13.0.

A clean run is now **641 passed / 0 skipped**, up from 630, plus 5,843
conformance vectors with no mismatches.

### v0.13.0 — *"Given Back"* (October 2026)

*Burnout 3: Takedown is playable end to end, and eleven contributed PRs from
three new contributors land beside it. The batch keeps finding things the runtime took and never
returned. A heap that handed a whole freed block to the next small request
and passed guest pointers to the host's* `VirtualFree`*, so nothing came back.
A directory search abandoned mid-way that kept its host slot after the handle
closed. A failed indirect call that rewound over its arguments before the
caller popped them again.* `pushad`*/*`popad` *emitted as TODOs, so the
registers a routine saved were never restored. None of them fails where it
happens; each surfaces later, somewhere else.*

**Contributed: lifter and recompiler**

- **`pushad`/`popad` were TODOs**, so a routine that saved every register
  with them returned with its caller's registers clobbered —
  *[@vyanhursky](https://github.com/vyanhursky)* (#167)
- **A failed indirect call to a caller-cleans function popped its arguments
  twice**: the failure path rewound over them, then the caller's
  `add esp, N` did too —
  *[@vyanhursky](https://github.com/vyanhursky)* (#169)
- **`rep movs` touching the hardware aperture used host `memcpy`**, whose
  vector loads skip the element-sized accesses trapped device memory needs —
  *[@vyanhursky](https://github.com/vyanhursky)* (#170)
- **Two kinds of join read a flag nothing assigns**: swapped-operand float
  compares, and a result snapshot meeting a compare snapshot. Each edge now
  computes the join's condition itself —
  *[@BearddOddity](https://github.com/BearddOddity)* (#159)
- **Manual entry hooks**: a `sub_XXXXXXXX_enter()` in the manual file runs at
  the top of the generated function on every call, direct ones included —
  *[@vyanhursky](https://github.com/vyanhursky)* (#168)

**Contributed: kernel**

- **Opt-in memory reclaim and high reservations.** `RECOMP_HEAP_RECLAIM` splits
  freed blocks, makes `NtFreeVirtualMemory` and `MmFreeContiguousMemory`
  actually free, and zeroes decommitted pages; `RECOMP_EXT_VMA` honours a
  reservation at a fixed address above the RAM mirrors. The heap table also
  gains a lock —
  *[@BearddOddity](https://github.com/BearddOddity)* (#158)
- **Opt-in guest synchronisation.** `RECOMP_TITLE_KEVENTS` gives a KEVENT a
  title built by writing its header a host event, instead of every wait on it
  failing at once; `RECOMP_GUEST_LOCK` runs one guest thread at a time —
  *[@BearddOddity](https://github.com/BearddOddity)* (#160)
- **Closing a directory mid-search leaked the host search**, and a reused
  handle value continued the old cursor —
  *[@vyanhursky](https://github.com/vyanhursky)* (#171)
- **Kernel small fixes**: NT pseudo-handles sign-extended on x64 (the CRT had
  retried `NtDuplicateObject` forever), `STATUS_CONFLICTING_ADDRESSES` → 487 so
  the CRT heap grows elsewhere, a 64-bit kernel call counter that no longer
  starts logging every call after 2^31, an OHCI short-packet underrun, MinGW
  thread-locals, two headless Ghidra scripts and a docs index by symptom —
  *[@BearddOddity](https://github.com/BearddOddity)* (#157)
- **Diagnostics**: `g_xbox_path_hook`, an `[EXIT]` line when a title ends
  itself, and an opt-in `RECOMP_CALL_PROFILE` —
  *[@BearddOddity](https://github.com/BearddOddity)* (#161)

**Contributed: build**

- **The runtime builds with GCC on Linux** —
  *[@eolandro](https://github.com/eolandro)* (#172)

**Toolkit fixes found on MechAssault, Wreckless and Half-Life 2**

- **A switch arm's resync left misaligned decodes inside it**: MechAssault's
  CRT `memcpy` ran an `inc esp` lifted from the middle of a real `mov`, and
  every 28–31 byte copy returned with ESP a byte off — *[@sp00nznet](https://github.com/sp00nznet)* (#135)
- **Jump tables named by their last slot** were measured as one entry, so
  `memmove`'s backward tail lost every arm after the table, epilogue included — *[@sp00nznet](https://github.com/sp00nznet)* (#134)
- **The save directory was relative**, so `SHCreateDirectoryExW` created
  nothing and a title probing `partition1` at boot quit to the dashboard — *[@sp00nznet](https://github.com/sp00nznet)* (#133)
- **String-reference labels no longer name code** (#163); **disasm trusts
  only seeds a run actually reached** (#164); clang-cl builds the NV2A shim
  (#165) — *[@sp00nznet](https://github.com/sp00nznet)*

**Burnout 3: Takedown, from its entry point to every game mode playable**

*One and two players. Most of what it needed is general: the XDK's USB and
DirectSound stacks handing the hardware physical addresses, an x87 that
honours precision control, and enough of the NV2A to draw a 3D game through
its own D3D8LTCG. All by [@sp00nznet](https://github.com/sp00nznet).*

**Lifter**

- **x87 results ignored precision control.** Under PC=24 (D3D's default) the
  significand now rounds to 24 bits (#149)
- **`lahf` lifted; unordered x87/SSE compares set ZF, PF and CF**, not
  "greater" (#150)
- **All eight SSE compare predicates**, 4-lane `sqrtps`/`rsqrtps`/`rcpps`,
  and bare `cmps`/`scas` (#151)
- **Switch tables whose displacement is not slot 0**: the CRT memcpy's
  unaligned-byte dispatch no longer silently skips the copy (#140)

**Kernel, memory and interrupts**

- The RAM mirror span no longer leaks 1.8 GB of reservation on Windows (#138)
- Physical page 0 is kept for the XDK USB stack (#143)
- ISRs and DPCs run at their IRQL and restore it; `KPCR.Irql` is published
  (#148)
- The DPC queue is locked, and `KDPC.Inserted` is honoured (#155)
- A game file the dump lacks is named once, `[FILE] missing <guest> ->
  <host>`, with a summary at exit; repeats of its FAILED line are counted,
  not printed. `RECOMP_TRACE=missing=all` also lists probes and every
  attempt, `=0` turns it off. NtOpenFile and IoCreateFile log their failed
  opens (and, under `all`, their successes), and POSIX returns
  PATH_NOT_FOUND for a missing directory, as Win32 does

**Audio**

- GP/EP DSP memory is left untrapped under `RECOMP_AC97_READY` (#139)
- The DSP doorbell ack runs whatever the front end is doing (#141)
- The APU resolves physical addresses into the contiguous window and
  delivers its interrupt (#147)

**USB**

- OHCI resolves physical descriptor and buffer addresses (#142)
- `RECOMP_PAD_SCRIPT` and `RECOMP_PAD_LIVE` drive a pad headless (#144)
- Up to four pads (`RECOMP_USB_PADS`), stick steps in pad scripts, and a
  rumble transfer no longer ends a control request (#154)

**NV2A**

- Vertex programs, register combiners, four texture stages, visibility
  reports, near-plane clipping, bilinear filtering, and a threaded
  rasteriser (#152)
- P8 textures sample through the stage palette (#145)
- `RECOMP_PB_REPORT_MS` (#146); `RECOMP_FB_DUMP_FLIPS=<n>` (with
  `RECOMP_FB_DUMP`) dumps the finished frame at every nth flip that drew
  something, up to 200 frames, for recordings (#156)
- The window title shows the XBE title (or the name the game sets); FPS and
  draws are added, once a second, only with `RECOMP_TRACE=title` (#153)

**Held:** #162, the pushbuffer executor from the X-Men Legends split, is a
draft and overlaps the executor that landed in #152; #128 is closed as split.

Merge fixups: #134's lifter half reduced to the one shape main's own fix
missed; #160's `KePulseEvent` block moved out of `KeReleaseSemaphore`, where
it never ran; #170's fixture renamed off glibc's `index`; #172's declarations
hoisted out of the macOS block so every POSIX host gets them.

A clean run is now **630 passed / 0 skipped**, up from 579, plus 5,843
conformance vectors with no mismatches.

### v0.12.0 — *"Never Taken"* (September 2026)

*Forty-one contributed PRs, and the bug that keeps turning up is a branch that
compiles and can never go the way the guest meant. A* `loop` *whose back edge
was always false, so every counted loop ran once. A* `js` *after a byte
subtract that read a zero-extended copy and was never taken. A join reached by*
`test X, X` *on one edge and* `cmp X, 0` *on the other that inherited no flags
and compiled dead. An* `rcl`*/*`rcr` *pair lifted as a comment, which took every
64-bit divide with it. None of these fail loudly; each one is a path the guest
takes on the hardware and the generated C never does. Alongside them, a set of
bring-up instruments whose whole purpose is to make a silent path say something.*

**Lifter and recompiler correctness**

- **`loop`/`loope`/`loopne` never decremented ECX** and branched on a flag
  variable nothing assigns, so a counted loop ran its body once and wiped the
  tracked comparison for the jcc after it —
  *[@NoRain211](https://github.com/NoRain211)* (#110)
- **After an 8- or 16-bit arithmetic or logic op, `js` was never taken and
  `jns` always was** — the sign test read the zero-extended result at 32 bits —
  *[@NoRain211](https://github.com/NoRain211)* (#120)
- **`test X, X` and `cmp X, 0` could not meet at a join.** They leave every flag
  identical, but the snapshot reconstructs them differently, so a block reached
  by one on each edge inherited no state and its branch compiled as never
  taken. SMT: Nine's video decoder has exactly that shape, and the dead branch
  smeared every picture horizontally —
  *[@fearkov](https://github.com/fearkov)* (#122)
- **`rcl` and `rcr` were emitted as comments.** MSVC's 64-bit divide helper uses
  them, so every `long long` division came out wrong —
  *[@fearkov](https://github.com/fearkov)* (#104)
- **`repe cmps`/`scas` never set CF**, so `memcmp` and `std::string::compare`
  never answered "less", and a zero-count compare reported "unequal" —
  *[@andeecollard](https://github.com/andeecollard)* (#124)
- **`frndint` rounded in the host's mode, not the guest's.** The CRT's `floor`
  and `ceil` load a rounding control and call it, so `floor(2.7)` was 3 — JSRF's
  animation tables read one past the end —
  *[@andeecollard](https://github.com/andeecollard)* (#126)
- **An untranslated instruction vanished into a comment.** It now carries
  `RECOMP_UNIMPL(text, va)`, which logs the first time the site is reached and
  stops there under `RECOMP_UNIMPL_TRAP=1`. *Existing game projects: copy
  `recomp_unimpl()` from `templates/new-game/src/recomp_manual.c` into yours,
  or the next regeneration will not link* —
  *[@andeecollard](https://github.com/andeecollard)* (#117)
- **Switch arms past a function's recorded end had no generated body**, so
  taking that case stopped on an unresolved indirect call (DOAXBV leaving View
  Collection). They get their own entries; existing bodies are byte-identical —
  *[@NoRain211](https://github.com/NoRain211)* (#131)
- **A function reached only by address that opens with a switch was never
  detected**, and its jump table was decoded as bogus functions —
  *[@andeecollard](https://github.com/andeecollard)* (#129)
- **Opt-in function coalescence**, `--coalesce-functions`: merge fragments that
  function identification wrongly split, from explicit JSON bounds, refusing
  any merge it cannot prove. The series also hardens CFG recovery for every
  title — callback tables reachable only through recovered code, non-dword
  jump-table scales, `iret` as a terminator —
  *[@NoRain211](https://github.com/NoRain211)* (#111–#116)
- **Indirect calls name their site**, and a small, fully translated target set
  recorded at runtime becomes guarded direct calls on the next generation. A
  miss falls back to normal dispatch, so a guard can only be slow, never wrong —
  *[@andeecollard](https://github.com/andeecollard)* (#130)
- **Every MMX helper checked against the instruction it stands for**, 4.7
  million cases — *[@fearkov](https://github.com/fearkov)* (#105)

**Runtime: kernel, USB, video, audio**

- **Guest buffers are bounds-checked before the host touches them.** A file
  read with a bad buffer or length walked the host past the end of guest memory
  and crashed inside the kernel; it now fails with `STATUS_ACCESS_VIOLATION` —
  *[@andeecollard](https://github.com/andeecollard)* (#89)
- **ADPCM blocks with a non-zero reserved byte were rejected**, which hardware
  accepts — about 4% of JSRF's audio went silent —
  *[@andeecollard](https://github.com/andeecollard)* (#121)
- **USB: four root-hub ports, a 4 ms frame tick and the done-queue
  handshake.** Ports 3 and 4 reset forever, enumeration raced the driver's
  timeouts, and the done queue was overwritten while the driver owned it. A
  raised IRQL now holds the interrupt off, bounded, so it cannot land in
  XAPI's half-built pipe setup; `RECOMP_USB_HC` picks the controller —
  *[@fearkov](https://github.com/fearkov)* (#90, #91, #96)
- **The stuck-interrupt watchdog turned off a working pad** after two seconds
  of ordinary 100 Hz reports; it now asks whether the driver acknowledged, not
  whether the status repeated. An unanswered `GET_REPORT` no longer ends input —
  *[@fearkov](https://github.com/fearkov)* (#107, #118)
- **`KeQuerySystemTime` advanced in 15.6 ms steps**, the host scheduler tick,
  not the console's resolution — *[@fearkov](https://github.com/fearkov)* (#119)
- **NV2A: the flip methods were matched 0x18 too low**, so the frame counter
  counted the wrong method and `WAIT_FOR_IDLE` was swallowed as a flip —
  *[@Heromachine](https://github.com/Heromachine)* (#101)
- **Every NV2A primitive number was one too low** — strips drew as fans, fans
  as quads — *[@fearkov](https://github.com/fearkov)* (#102)
- **Pushbuffer GET ran ahead of the executor**, letting D3D overwrite commands
  not yet read, and a ring wrap dropped a submission per lap —
  *[@fearkov](https://github.com/fearkov)* (#97)
- **YUV textures sampled as flat colour**, alpha blending was ignored, and the
  window showed the frame being drawn instead of the one finished —
  *[@fearkov](https://github.com/fearkov)* (#103, #108, #99)
- **Asynchronous reads answer `STATUS_PENDING` under `RECOMP_ASYNC_IO`**, and
  a crash report with no stack left says so instead of printing an empty chain —
  *[@fearkov](https://github.com/fearkov)* (#93, #95)

**Bring-up instruments**, all opt-in — *[@fearkov](https://github.com/fearkov)*

- `RECOMP_WATCH=<va>` names the guest code that writes a value (#92);
  `--force-return ADDR=VALUE` answers a function with a constant instead of
  hand-editing generated C (#100); `RECOMP_DSP_ACK` and `RECOMP_POKE` complete a
  DSP command word and hold a guest global (#98); `RECOMP_PAD_PRESS` and
  `RECOMP_KEYBOARD` stand in for a pad nobody has (#94, #106);
  `RECOMP_TEX_DUMP_EVERY` (#123); raised-IRQL holder tracing (#125); and the
  docs now recommend `--split 250`, since 1000 does not build in 15 GB (#109).

**Also in this release**

- A "Runs, Never Draws a Frame" section in `docs/pipeline/06-debugging.md`,
  prompted by a Discord question about Black: the Wreckless lesson that a failed
  audio probe can skip a title's entire engine init, and which switches tell
  the cases apart.
- Merge fixups: a per-thread floor in the buffer check that refused worker
  threads' reads; a fused `test`+`jcc` that disagreed with its own snapshot; an
  `iret` in data that aborted all of Wreckless's generation; MSVC builds of
  #125 and `apu_mmio_hook.c`.

**Held:** #128, the X-Men Legends bring-up, is careful work that changes
threading, IRQL, heap and APU behaviour for every title at once; it has been
asked to split so each part can be checked on the titles that already run.

A clean run is now **579 passed / 0 skipped**, up from 386, plus 5,741
conformance vectors with no mismatches.

### v0.11.0 — *"Nothing Said So"* (September 2026)

*Twenty-seven contributed PRs, and almost every one of them is a defect that had
no voice. A pushbuffer executor reporting* `draws 0` *for a title submitting
geometry every frame. Thirty of thirty-two audio mixbins computed correctly and
thrown away, with no counter anywhere to say so. A 2,500-line APU that nothing
in the tree could call. A watchdog that could not read the register a title was
hanging on. An* `__SEH_prolog` *detector whose "not found" was indistinguishable
from a CRT that has none. The previous release was named for the negative
control, the test that fails on purpose so a passing one means something. This
one is named for what happens when nothing is watching at all.*

**Seven lifter defects, found by differential fuzzing against an independent
x86 core** — each paired with a negative control that feeds the harness the
pre-fix expression and requires it to fail —
*[@andeecollard](https://github.com/andeecollard)* (#69–#72, #75–#77)

- **Rotates ran at 32 bits whatever the operand was.** Every narrow read in the
  lifter arrives zero-extended, so a byte rotate happened inside a 32-bit word:
  the bits that should wrap at bit 7 landed in bits 31..8, and the store threw
  them away. `ror al, 2` on 0x01 gave 0x00 where x86 gives 0x40. The count is
  masked to five bits and only *then* reduced modulo the width, so `rol al, 16`
  is the identity and came back zero. Same defect class as the `sar` width bug
  fixed two releases ago — that one was found and the rotates beside it were
  not — *[@andeecollard](https://github.com/andeecollard)* (#69)
- **`bts`/`btr`/`btc` reported the bit they left, not the bit they found.** All
  four bit-test instructions copy the tested bit into CF, but only `bt` leaves
  it alone. The carry condition was rebuilt at the consumer by reading the bit
  a second time — which for the other three reads back what the instruction
  had just written. `jb` after `bts` was always taken, after `btr` never, after
  `btc` exactly backwards. That is the test-and-set idiom, *"did I claim this
  or was it already taken?"*, reading its own answer, with no input for which
  guest code could observe the truth. MSVC emits it for lock acquisition and
  for the character-map loops behind `strpbrk`/`strspn`/`strcspn` —
  *[@andeecollard](https://github.com/andeecollard)* (#70)
- **The sign flag after a compare was computed with signed overflow.** `js`
  came out as `(int32_t)(_fas - _fbs) < 0`, and that subtraction overflows for
  exactly the inputs the sign flag is being asked about. `cmp 0x80000000, 1`
  leaves 0x7FFFFFFF on the hardware so SF is 0; in C it is `INT_MIN - 1`, and
  from `-O1` the compiler is entitled to fold `a - b < 0` into `a < b` and
  answer 1. Both gcc and clang do, so the emitted program's meaning changed
  with the optimisation level. Subtracting unsigned at the operand's own width
  and taking the top bit is SF exactly, at every width, with no undefined case
  — *[@andeecollard](https://github.com/andeecollard)* (#71)
- **`popfd` was listed as an instruction that preserves EFLAGS**, next to
  `pushfd`, which genuinely does. `popfd` replaces every flag, so `cmp eax,
  ebx; popfd; je` resolved the branch from the comparison the restore existed
  to discard. The file already knew: the `neg`/`sbb` peephole four hundred
  lines away carries an explicit `!= "popfd"` guard that the main tracking loop
  never got — two statements about the same instruction, disagreeing —
  *[@andeecollard](https://github.com/andeecollard)* (#72)
- **`shld`/`shrd` ignored x86's count rules, and a zero count wrote.** The
  count is masked to five bits, and a masked count of zero must leave the
  destination alone. The emitted expression built `src >> (32 - cnt)`, so a
  count of zero shifted by the operand's full width — undefined in C, and on a
  host that reduces the shift amount modulo the width it returns `src` whole,
  landing `dst | src` for an instruction that must not write at all.
  `_lift_shift` states the rule for `shl`/`shr`/`sar` next door; the
  double-precision pair never got it. Not latent: the title it was found on
  runs `shrd eax, edx, cl` twice with a runtime count —
  *[@andeecollard](https://github.com/andeecollard)* (#75)
- **`movsd` is two instructions and the dispatcher picked by name.** The string
  `MOVSD` copies a dword from `[esi]` to `es:[edi]`; the SSE2 `MOVSD` moves a
  scalar double in or out of an xmm register. They share a mnemonic and nothing
  else, and the string branch runs first, so `movsd xmm0, qword ptr [eax]`
  walked `esi` and `edi` and touched neither operand the instruction names. The
  load never happened and the register kept its old value, silently —
  *[@andeecollard](https://github.com/andeecollard)* (#76)
- **The result-setter family rebuilt its condition at the consumer.**
  `and`/`or`/`xor`, `add`/`sub`, `adc`/`sbb`, `neg` and the shifts all write
  their destination, and the jcc reading their flags can be several blocks
  later, so `and eax, 0x0F; mov eax, 0x99; jne` asked about 0x99. `inc`/`dec`
  already published their result into `_fa` at the write for exactly this
  reason, with a comment saying why — two instructions out of fourteen. This
  extends that rule to the rest —
  *[@andeecollard](https://github.com/andeecollard)* (#77)

**Ten fixes from bringing up a real title**, each one a place where the runtime
stopped a step short of something the title needed and said nothing about it —
*[@fearkov](https://github.com/fearkov)* (#73, #74, #80–#87)

- **A loop head lost its only exit test.** Blocks are lifted in address order,
  so the predecessor on a back edge sits *after* the block it reaches and has
  no out-state on a single pass. The join correctly refuses to guess, the `jcc`
  at the top falls back to `_flags` — a variable nothing ever assigns — and the
  branch compiles as never taken. Mid-function that costs a little accuracy; at
  the top of a counted loop it removes the exit. In the XMV decoder's row
  padding the loop stored eight bytes and advanced `edi` by sixteen forever,
  walked off the framebuffer and took the process with it. The state is settled
  to a fixed point before emitting now, and `sub eax, ecx` and `dec eax` are
  allowed to merge on the one thing a `jz` is actually asking —
  *[@fearkov](https://github.com/fearkov)* (#86)
- **`__SEH_prolog` detection required the four-push form.** The second byte
  marker is `lea ebp, [esp+0x10]`, and that offset is not a constant — it
  counts the slots the helper pushed before it. The three-push form lands on
  `0x0C` and was undetectable. Silent, because "not found" is indistinguishable
  from a CRT that has no `__SEH_prolog`, which is a normal result: every SEH
  function then kept its caller's stale `ebp`, so the first frame-relative
  store landed in the *caller's* frame and the epilogue cut the stack back to
  it. A title can also link both forms, and returning the first match meant the
  winner was decided by nothing but the lower address —
  *[@fearkov](https://github.com/fearkov)* (#87)
- **`NV097_DRAW_ARRAYS` was not handled by the pushbuffer executor.**
  `BEGIN_END` arrives, `END` arrives, and in between comes a run description —
  first vertex and count — rather than the index list the draw path wants, so
  every batch was dropped with `idx_count == 0` and the report said `draws 0`.
  A title submitting geometry every frame looked exactly like one submitting
  none. Decoding the run into indices turns the same seconds of the same title
  into 30,541 draws, checked against the pixel count rather than asserted —
  *[@fearkov](https://github.com/fearkov)* (#81)
- **The emulated APU was unreachable.** `src/apu/` is a working ~2,500-line
  extraction of xemu's MCPX APU, and three independent gaps — each sufficient
  alone — meant nothing in the tree could call any of it.
  `apu_hook_handle_mmio` sits under a comment reading *"called from VEH in
  main.c"* and no `main.c` called it; `g_apu_state` was never assigned; and
  `xbox_apu` never linked `xaudio2_8`, which stayed invisible for as long as
  nothing referenced the archive — *[@fearkov](https://github.com/fearkov)*
  (#84)
- **The AC'97 channel reset had to complete on the write.** MSVC hoisted the
  load out of the wait loop, so the title reads the control register exactly
  once, a few instructions after writing it, and spins forever on that single
  value. A thread clearing the bit afterwards is racing a window a few
  instructions wide and gets one attempt; measured, it loses. Trapping the
  write — read-only page, single-step, mask RR out, re-protect — is the only
  version that is there in time — *[@fearkov](https://github.com/fearkov)*
  (#82)
- **USB enumeration stopped one step short**, six ways. A driver starting a
  fresh reset writes `SetPortReset` and `ClearPortResetStatusChange` in the
  same word, and the write-1-to-clear line ran *after* the handler set PRSC and
  wiped the bit that same write had just raised — so the port reset forever
  while looking connected, enabled and powered the whole time. Plus:
  descriptors live in the contiguous window the bounds check rejected, no frame
  clock, a control data stage that restarted every descriptor, only the control
  list walked, and a done queue never retired —
  *[@fearkov](https://github.com/fearkov)* (#85)
- **`RtlNtStatusToDosError` answered 317 for every status it did not know.**
  317 is `ERROR_MR_MID_NOT_FOUND`, *"there is no message text for this
  number"* — an honest default for an unmapped failure and the wrong answer
  entirely for a status that is not one. A resource loader that starts an
  asynchronous read and marks the object as loading only on `ERROR_IO_PENDING`
  never marked it, so the poll that finishes the load reported "not started" on
  every frame and the title sat in its first boot state forever with input,
  audio and rendering all working — *[@fearkov](https://github.com/fearkov)*
  (#80)
- **The watchdog could not read the registers a title hangs on.** The peek
  accepted only addresses below 64 MB, which reads as "RAM" but is not the
  question: every aperture the runtime maps is mapped at the same offset and is
  just as dereferenceable. Peeking `0xFD800044` printed nothing at all — not a
  value and not an error — so the design note promising *"run the title and the
  watchdog sample will name the register"* was not true for the case it was
  written for. Also samples on an early exit, since a title whose `main()`
  returns during init never reaches the watchdog at all —
  *[@fearkov](https://github.com/fearkov)* (#83)
- **The DVD device open and the media check behind it.** A title checking its
  media opens `\Device\CdRom0` itself — the bare device — and the path table
  carried only the form with a trailing separator, which is the prefix for
  reading a *file* off the disc. The open failed, the title read that as "no
  disc", and it exited through `HalReturnToFirmware` before drawing a frame —
  *[@fearkov](https://github.com/fearkov)* (#74)
- **The runtime cross-compiles with MinGW-w64.** Two macro collisions, 51
  errors before anything links. `KernelMode` and `UserMode` are ordinary words
  that the Windows SDK uses as struct member names, so object-like macros
  rewrote those declarations to `WINBOOL 0;`; enum constants live in a
  different namespace and coexist. And the `__debugbreak` guard tested
  `_MSC_VER` where it needed `_WIN32` — MinGW is neither, and declares a real
  one. MSVC on Windows stays the reference environment; this adds a host —
  *[@fearkov](https://github.com/fearkov)* (#73)

**The APU was mixing thirty-two submix bins down to two.** `mcpx_apu_dsp_frame`
read `mixbins[0]` and `mixbins[1]` and discarded the other thirty. On hardware
the GP and EP do that mixdown; here they are stubs, so thirty bins were computed
correctly and thrown away every frame with no counter anywhere to say so. Titles
route their 3D positional voices — their sound effects — to bins above 1.
Measured over one 200-second gameplay run with a positive control beside it:
557,466 music voice-frames heard and none lost, 377,768 effect voice-frames
produced correctly and discarded. Music is on 2D voices and lands in bins 0 and
1, which is why the music was always audible and no effect ever was, and why
several investigations looked everywhere but this line. Even bins left, odd bins
right, behind `RECOMP_APU_MIXDOWN_ALL` (default on) because it changes audible
output for every title — *[@andeecollard](https://github.com/andeecollard)*
(#67)

**The Xbox memory model runs on a POSIX host**, and building it found five bugs
that were not about POSIX at all. The sentinel bug: `for (i = 0; try_bases[i] !=
0 || i == 0; i++)` stopped *at* the terminating zero rather than using it, so
the "let the OS choose" fallback never ran — invisible on Windows, where a low
base succeeds, and fatal on arm64 macOS, where every fixed base sits inside
`__PAGEZERO`. `MapViewOfFileEx` used bare `MAP_FIXED`, which silently unmaps
whatever occupies the range while Win32's contract is to fail, so with an
OS-chosen base the 28 RAM mirrors landed straight through the process's own
libraries and heap: the original SIGSEGV was not a failed mapping but a
successful one on top of something live. `VirtualFree(ptr, 0, MEM_RELEASE)`
returned TRUE without unmapping anything. Shutdown released none of five
regions. And `MmGetPhysicalAddress` had two implementations that disagreed —
the bridge translated, the kernel returned its argument unchanged — so the
answer a title got depended on which dispatch path it took, and the corruption
surfaces as wrong geometry with nothing naming the function —
*[@dplewis](https://github.com/dplewis)* (#60)

**The conformance suite runs in Docker, and on macOS from a setup script.** Two
MSVC images, because no single one does both halves on Apple Silicon: `link.exe`
is I/O-bound over memory-mapped files and never finishes under 32-bit emulation,
while Rosetta cannot execute 32-bit x86 at all. Build on amd64, execute on i386
— *[@dplewis](https://github.com/dplewis)* (#59)

**Tooling.** Deterministic differential fuzzing through the existing
native-versus-lifted runner, with seeded sequences and boundary-heavy inputs
reproducible by seed and case index (#62). `tools/doctor.py`, a read-only
bring-up report joining function recovery, identification and ABI artifacts,
translation statistics and runtime warnings into one ranked list of what to look
at next (#64). A Media Foundation WMA-to-PCM backend, with a synthetic CC0
fixture and an injected read-error case so the failure path is tested rather
than assumed (#65). An inventory of flat basic-block dispatch, which measures
what a byte-indexed x64 dispatch table would cost before anyone writes one (#63)
— *[@NoRain211](https://github.com/NoRain211)*. And an SVOD container reader, so
`coverage_oracle.py` can finally be given its second argument: the container is
plain XDVDFS with SHA-1 hash blocks interleaved at a fixed stride, and the gate
checks kernel imports resolving to real names rather than a header magic,
because a flat `dd` of the data files still parses correctly and is wrong every
0x1000 bytes — *[@andeecollard](https://github.com/andeecollard)* (#78)

**Two tests were reading state they had not set up.** `test_icall_feedback`
never passed `--functions`, so it fell back to
`tools/disasm/output/functions.json` — a build artifact of whatever title the
developer last disassembled. Absent on a clean checkout, so both tests passed;
disassemble a title first and they fail, correctly, because that title has real
functions covering the addresses the test seeds —
*[@fearkov](https://github.com/fearkov)* (#79). And
`test_unmangled_names_are_rejected` asserted a fact about Windows: `onexit` is a
Microsoft CRT name and free everywhere else, so the negative control demanded a
compile failure that could not happen off MSVC —
*[@dplewis](https://github.com/dplewis)* (#61)

**Also.** Three things were fixed on integration. PR #75's standalone
double-shift harness compiles the lifted statement on its own, so #77's new
`_fa`/`_fas` snapshot had no declaration there — the two are correct separately
and only collide when merged. #60 reached for `sysconf(_SC_PAGESIZE)` in
`xbox_memory_layout.c`, which builds on Windows too; `GetSystemInfo` supplies it
there. And — fittingly for this release — the compiled arm of #71's own test,
the load-bearing half that proves the sign-flag fix at `-O2`, searched `CC`,
`cc` and `gcc` and never `clang`, so it skipped on the platform the project
targets. A clean run is now **386 passed / 0 skipped**, up from 272, and
`tools.conformance` reports 5,261 vectors and 211 function vectors with zero
mismatches.

### v0.10.0 — *"Negative Control"* (September 2026)

*Twenty contributed PRs, and the thread running through them is the gap between
a thing being declared and a thing being true. A function declared with nine
arguments that takes ten. An argument declared on the stack that arrives in a
register. A shift declared arithmetic that was logical. A test suite declared
passing that was skipping. Several of these arrived with a* negative control —
*a second test that feeds the harness the pre-fix code and requires it to fail,
on the grounds that a sweep passing against both spellings is testing nothing.
That is the right instinct, and it names the release.*

**Fourteen fixes from one contributor, found by driving a real title through
the pipeline** and chasing each wrong answer back to its cause — the largest
single batch the project has taken. Each arrived with a regression that fails
without it — *[@GTTeancum](https://github.com/GTTeancum)* (#41–#45, #47–#51,
#53–#56)

**Four kernel calls had the wrong ABI.**

- **`NtQueryDirectoryFile` was declared with nine arguments and has ten.** The
  missing `FileInformationClass` meant every argument after it was read one slot
  early — the search mask and restart flag came from the wrong places — and the
  bridge popped 36 bytes where the guest pushed 40. A four-byte stack leak per
  call, which is the kind that runs for a while and then does not. The
  enumeration also returned the host's `.` and `..`, which FATX does not have —
  *[@GTTeancum](https://github.com/GTTeancum)* (#51)
- **`KfRaiseIrql` and `KfLowerIrql` are `__fastcall`**, so their argument
  arrives in `CL` and the bridge was reading it off the stack. The cleanup table
  already said zero bytes, so the value read was whatever sat at that address —
  *[@GTTeancum](https://github.com/GTTeancum)* (#54)
- **Counted object names were read as NUL-terminated.** The XDK passes a
  directory name with a trailing wildcard and `Length` shortened to exclude it,
  without writing a NUL at the new end, so the path picked up the wildcard and
  whatever followed it in guest memory. The same fix made
  `ObjectAttributes->RootDirectory` real rather than always `NULL`, which is what
  lets a title open a save file relative to the directory handle it just
  enumerated — *[@GTTeancum](https://github.com/GTTeancum)* (#53)
- **`MmGetPhysicalAddress` returned the virtual address unchanged.** For the
  contiguous arena — the virtual *window* onto physical RAM — that hands a DMA
  consumer an address with the high bit still set —
  *[@GTTeancum](https://github.com/GTTeancum)* (#55)

**Three pieces of kernel state that were the wrong shape.**

- **The pending kernel-dispatch slot was a single process-wide global.** Two
  threads resolving an import at the same time raced, and the loser invoked the
  *other* thread's service, popping that one's argument count off its own stack.
  Thread-local now: a one-word change, and worth finding —
  *[@GTTeancum](https://github.com/GTTeancum)* (#43)
- **`IdexChannelObject` was exported as an opaque self-pointer.** It is a
  structure, and guest file-close code walks `DeviceQueue.DeviceListHead` at
  +0x28, where it found nulls. Host-backed synchronous I/O never enqueues guest
  IRPs, so the honest answer is a correctly formed *empty* circular list —
  *[@GTTeancum](https://github.com/GTTeancum)* (#45)
- **The EEPROM advertised mono audio with AC3.** `XC_AUDIO` was set to
  `0x00010001`, and in that field 1 means *mono*. A title asked the console what
  it was plugged into and was told one channel plus an encoded output path that
  does not exist — *[@GTTeancum](https://github.com/GTTeancum)* (#56)

**Six x86 semantics the lifter had subtly wrong.**

- **`SAR` shifted at 32 bits regardless of operand width.** Every narrow read
  arrives zero-extended, so `(int32_t)` on an 8- or 16-bit operand never saw a
  sign bit and the shift was a logical one wearing an arithmetic cast. `sar al,
  1` on `0x80` gave `0x40` where x86 gives `0xC0` — a negative number halved into
  a positive one, which is how a fixed-point divide or a signed average goes
  wrong without ever faulting. The count is masked to five bits as x86 does, and
  CF comes from the sign-extended value so a count at or past the operand width
  still reports the sign bit. Found independently by two people —
  *[@GTTeancum](https://github.com/GTTeancum)* (#50) and
  *[@andeecollard](https://github.com/andeecollard)* (#57)
- **`INC`/`DEC` destroyed the carry flag they are defined to preserve.** The
  whole point of `inc` over `add reg, 1` is that CF survives it. Their own flags
  were no better: `js`, `jl` and friends re-read the destination at the branch,
  so a `mov` in between changed the answer, and OF and PF were not modelled at
  all — *[@GTTeancum](https://github.com/GTTeancum)* (#44)
- **`jbe` and `ja` after `and`/`or`/`xor` were folded to constants.** Those
  instructions do clear CF, so `jb` and `jae` after one really are 0 and 1 — but
  `jbe` is CF|ZF and `ja` is !CF && !ZF, and ZF is whatever the result was.
  Collapsing all four meant `and eax, eax; jbe` never branched and `ja` always
  did: wrong exactly when the result is zero and right the rest of the time, so
  it survives ordinary traffic and then takes the wrong arm on the empty list,
  the null handle, the zero count —
  *[@andeecollard](https://github.com/andeecollard)* (#57)
- **`FIST`/`FISTP` ignored the guest's rounding mode**, lifting to `llrint`,
  which rounds by the *host's*. The era's CRT `_ftol` sets round-toward-zero and
  then converts, so the truncation it asks for silently became round-to-nearest:
  the 255.5 a colour-packing path expects to floor to 255 became 256, and every
  channel of white wrapped to 0 — *[@GTTeancum](https://github.com/GTTeancum)*
  (#47)
- **`FXAM` was not implemented, and the status word was rebuilt from scratch at
  every read.** `fnstsw` derived C0/C2/C3 from the comparison result alone, so a
  classification instruction contributed nothing and a title asking "is this a
  NaN, a zero, an infinity?" got the last *compare* back. The condition bits are
  shared x87 state now, so they survive a call the way the hardware's do —
  *[@GTTeancum](https://github.com/GTTeancum)* (#49)
- **A classic `push ebp; mov ebp, esp` prologue pushed an uninitialised C
  local.** The generated `ebp` was only seeded from the caller's frame for
  *frameless* functions, and a function with a real prologue reads it on its very
  first statement, so the guest's saved-frame chain got an indeterminate word
  that the epilogue pops back. Reached from both directions and merged together:
  one seeds it from the caller's frame, the other initialises the declaration,
  and the fix wants both — *[@GTTeancum](https://github.com/GTTeancum)* (#48) and
  *[@andeecollard](https://github.com/andeecollard)* (#57)

**Two recovery passes that were guessing.** Comparison snapshots were discarded
at any control-flow join whose predecessors compared different registers — the
operands differ but the runtime slots they save into do not, so a shared consumer
can use whichever path actually ran (#41). And a bare immediate could split an
instruction the sweep had already decoded: an integer constant landing in an
unclaimed code gap is weak evidence, and treating it as a function entry carved
the real instruction stream in half (#42) —
*[@GTTeancum](https://github.com/GTTeancum)*

**Display gamma ramps.** `SetGammaRamp` and `GetGammaRamp` were empty stubs that
took their arguments and dropped them, so a title that dims the screen for a fade
simply did not — invisible until you know the fade is missing rather than
instant. Implemented as a presentation-time transform, which is the part worth
having: the ramp is applied on the way to the swap chain and the guest's own
pixels are snapshotted first and copied back after, so a title that reads its
backbuffer back still sees what it drew, and a failed `Present` does not leave
gamma baked into guest memory. Runs on a deferred context so the game's bound
pipeline survives, and an identity ramp costs no GPU work at all —
*[@NoRain211](https://github.com/NoRain211)* (#46)

**The conformance suite no longer needs Windows to prove anything.** It proves
the lifter correct by running each snippet as real x86 and comparing, which meant
a 32-bit MSVC — everywhere else it skipped, and a skip proves nothing. A
`linux/386` container now supplies the toolchain and the CPU while the lifting
stays on the host. Two details make it trustworthy rather than merely green:
what is substituted is the toolchain and never the comparison, and the corpus and
XBE phases, which genuinely need PE linking, report as *skipped* rather than
passed. The sharpest find is in the harness — the native side deliberately runs
the x87 at 53-bit precision, and musl's i386 `libm` needs extended precision for
its argument reduction, so leaving that in force made `cos(100.0)` come back as
-1.27e16 — *[@dplewis](https://github.com/dplewis)* (#52)

**The Darwin `TODO`s became implementations.** `IsDebuggerPresent` reads
`P_TRACED` on macOS and `TracerPid` on Linux instead of answering "no"
everywhere; `SecureZeroMemory` uses `memset_s`; `GlobalMemoryStatusEx` assembles
its answer from `hw.memsize`, the Mach VM statistics and `vm.swapusage`. The best
of them is `anon_map_fd`, which on macOS had been returning a literal `0` — a
valid file descriptor, and specifically *stdin*, so every file mapping on that
path was quietly backed by the wrong thing. Plus
`InterlockedCompareExchange64` and waitable-timer handles —
*[@dplewis](https://github.com/dplewis)* (#38, #39, #40)

**Also.** Four defects were fixed on integration, all on paths the Windows build
cannot reach — so none were wrong at review time, they were unbuilt. One PR
called `__debugbreak()`, an MSVC intrinsic, from inside the half of
`win32_compat.c` guarded by `!defined(_WIN32)`, where clang rejects it outright;
`win32_compat.c` is now compile-checked under Linux rather than assumed. The
waitable timers shipped `Create` and `Cancel` with no `SetWaitableTimer` and no
`wait_single` case, so a wait on one returned immediately; both are wired up.
And the test suite was itself half-skipping: nine of the compile-and-sweep tests
need a C compiler on `PATH`, and without one they skip rather than fail — 272
tests pass where 237 did, and the difference is entirely tests that had been
sitting out.

### v0.9.0 — *"Quietly Wrong"* (September 2026)

*A release of contributed fixes, and nearly all of them share a shape: the code
ran, returned, and was wrong, with no error anywhere. A stub that answers 0. A
flag that was dropped instead of preserved. A value rounded the wrong way. A
blend state that failed to create and left the previous one bound. None of them
look like a bug from where you find them.*

**Every kernel ordinal is routed.** All 371 Xbox kernel exports — 347 function
ordinals plus 24 data exports — now have either a real bridge, a documented
stub, or a data entry. The ~136 that were unrouted fell through to a silent
return-0, which is worse than a crash: the title carries on with a plausible
answer it never asked for. The structural piece is a guest-VA to host-HANDLE
shadow table — a `KEVENT`/`KSEMAPHORE`/`KMUTANT` created through
`KeInitializeEvent` lives in *guest memory* and is not a handle, and
`KeSetEvent` and the `KeWaitFor*` pair had been treating the VA as one. The
audit that was supposed to catch all this was itself broken and passing: its
regexes anchored on a function's *name*, the file gained a comment mentioning
that name, the comment matched first, and the check was skipped entirely —
*[@DarthSidious666](https://github.com/DarthSidious666)* (#32)

**Two generator bugs that stop the build.** `cmovcc` reads CF exactly as a
`jcc` does, but the carry-declaration scan looked only at `jcc` and `setcc`, so
a `cmovb` after an `add` emitted `if (_cf)` with `_cf` never declared. And a
guest function whose recovered name is a reserved C identifier or a Win32
export collides at compile or link time — Black has a function literally named
`onexit` (C2373 against UCRT's), Nightfire re-exports shims named exactly like
the APIs they wrap (LNK2005 against `kernel32.lib`). Both take the `_<addr>`
suffix `func_id` already gives duplicate names —
*[@DarthSidious666](https://github.com/DarthSidious666)* (#28)

**MMX was losing comparisons and rounding by hand.**

- **Fifteen implemented MMX forms were missing from the EFLAGS-preserve set**,
  so the lifter dropped the live comparison before them and recomputed. `cmp
  eax, 0; pavgb mm0, mm1; sete al` returns 1 on the CPU and returned 0 lifted —
  *[@NoRain211](https://github.com/NoRain211)* (#34)
- **`PADDUSW`/`PSUBUSW` became TODO comments** while the `MOVQ` loads and
  stores around them still ran, so a store published the unchanged value —
  *[@NoRain211](https://github.com/NoRain211)* (#33)
- **Float-to-MMX conversion added 0.5 and cast**, rounding halfway away from
  zero regardless of MXCSR, and range-checked against a *float* `INT32_MAX`
  that rounds up to 2147483648 and admits an out-of-range cast. Uses the SSE
  scalar conversions on x86 now — *[@NoRain211](https://github.com/NoRain211)*
  (#35)

**Two D3D8 states that were wrong in the invisible direction.**

- **Colour blend factors were copied into the alpha fields**, which D3D11
  rejects, so a guest `SRCCOLOR` or `DESTCOLOR` failed `CreateBlendState` with
  `E_INVALIDARG` and left the *previous* state bound — a wrong blend rather
  than a missing one — *[@NoRain211](https://github.com/NoRain211)* (#36)
- **`D3DFVF_XYZRHW` threw RHW away** and emitted clip W = 1, so pretransformed
  geometry landed in the right place with its texture coordinates interpolated
  affinely across it — *[@NoRain211](https://github.com/NoRain211)* (#37)

**The POSIX build works again.** Missing includes that C99 turned from warnings
into errors, `strtok_s` where POSIX wants `strtok_r`, and no implementation at
all for `GetFileSizeEx` or the Slim reader/writer locks. An `SRWLOCK` is usable
straight from `SRWLOCK_INIT` and is by definition taken from several threads
with nothing else held, so unlike the condition variables its first use
genuinely races, and it is serialised accordingly. Also caught the FATX
geometry constants being defined inside the `_WIN32` half and referenced from
the POSIX half — *[@dplewis](https://github.com/dplewis)* (#27)

**A real flip drives the frame counter.** `FLIP_STALL` now advances every
registered swap counter, and while those arrive the 62 Hz fallback timer stands
down. That timer exists for a title nothing presents for; once the pushbuffer
executor is actually running flips it is the wrong clock and an actively
harmful one. Half-Life 2's loader paces its intro video on this count, so a
62 Hz timer against an executor managing a fraction of a frame per second ran
the video forward in virtual time far faster than it could be drawn — which
looks exactly like a stalling, blocky video rather than a clock running away.
The rasteriser's per-pixel surface check moved to once per batch alongside it:
`dma_resolve` walked the arena high-water mark twice per pixel to guard a
rasterisation cheaper than the guard, and neither answer can change mid-batch.

**An IDA path for name recovery**, alongside the Ghidra one. Not a port of
pcrecomp's four IDA scripts — one exporter that writes the same
`functions.json`/`symbols.json` `merge_names.py` already reads, so the merge,
the placeholder filter, the sanitising and `--apply` stay where they are.
IDA's FLIRT and Ghidra's FidDb are the same idea with different coverage and
neither is a superset, so running both and taking the union names more than
either alone. `merge_names` learned IDA's autonames while it was there — `loc_`
is IDA's `LAB_`, and `jpt_`/`algn_`/`asc_`/`stru_` have no Ghidra equivalent,
so without them an IDA export merges thousands of addresses-in-disguise into
the recompiler.

**Also.** `write_if_changed` in the translator — a regen rewrites all 54 chunks
of generated C, and an mtime bump on identical bytes costs a full `/O2` rebuild
of 365 MB for nothing.

### v0.8.0 — *"Snapshot"* (September 2026)

*Half-Life 2 loads a level and draws its own loading screen. Most of what
stood in the way was one mistake wearing different clothes: a value read at the
wrong moment.*

**Read where it is set, not where it is used.**

- **An SSE compare was rebuilt at the branch, not recorded at the compare.**
  `comiss` lifted to a comment and the comparison was reconstructed at the
  consuming `jcc` from the operands as they read *there* — which is the same
  comparison only if nothing in between writes them. MSVC writes them
  constantly: `comiss xmm5, [esi + eax*4]` followed by `lea eax, [esi + eax*4]`
  means the address register becomes a pointer before the branch reads it. The
  generated C evaluated the operand with `eax` already holding `0x1438C348`,
  which wraps to guest `0x651BCD20`. 19 of Half-Life 2's 12,617 float compares
  have that shape; rare, and silently fatal in each.
- **`xor reg, reg` cleared the register but not the carry flag**, so a later
  `adc`/`sbb` borrowed a carry the hardware had cleared — with conformance
  cases — *[@NoRain211](https://github.com/NoRain211)* (#22)
- Carry conditions are lowered from the snapshot rather than reconstructed
  after the write, and `cmpxchg` declares the snapshot it needs.

**A missed function boundary skips an epilogue, and an epilogue is where locks
are released.** The orphan-recovery pass accepted a recovered block only if it
reached a `ret`, so a block ending in `jmp` stayed a stub that pops a return
address and returns. Half-Life 2's CRT `_lock` helper exits its scan loop
through exactly that shape, and the stub skipped the `__finally` that calls
`_unlock`. Traced by address, every CRT lock balanced except `_OSFHND_LOCK`:
15 takes, 0 drops. Critical sections are recursive, so the holder kept running
and only the *second* thread blocked — which is why it read as an AB-BA
deadlock between two locks rather than one lock leaking. With that fixed, a
level load goes from 7.8 MB and a deadlock to 15.3 MB with real locks. Four
more boundary shapes recovered alongside it: tail calls, vcall thunks,
`__SEH_prolog` frames, and constant accessors with no frame at all.

**A DMA-object offset is physical.** `SET_SURFACE_COLOR_OFFSET` and
`SET_VERTEX_DATA_ARRAY_OFFSET` are offsets into a DMA object, not guest VAs,
and the pushbuffer executor only corrected for that when the offset would have
hit the loaded image. Whether it does is an accident of where the image ends —
Half-Life 2's colour surface clears it by 700 KB — so the executor cleared
1.2 MB of black through the guest heap while the real framebuffer sat untouched
in the contiguous window. The test is now the contiguous arena's high-water
mark, which is an answer rather than a guess.

**Vertex colours arrive as D3DCOLOR.** `fetch_attr` had no case for NV2A format
0 — a DWORD `0xAARRGGBB` whose little-endian bytes run B,G,R,A, the reverse of
every other format it handled — so the fetch failed and the caller's white
fallback took over, which is indistinguishable from a title asking for white.
The colour is also found by format now rather than by slot: slot 3 is diffuse
by convention and HL2 puts it in slot 5.

**Contributed.**

- **The FVF position field was tested as bits** — `fvf & D3DFVF_XYZRHW` is a
  bit test against an encoded field, so `D3DFVF_XYZB1` tested as transformed,
  and the attribute offset stepped over blend weights and normals as if they
  were absent — *[@NoRain211](https://github.com/NoRain211)* (#23)
- **DirectSound cursors and the mixer disagreed**, so `SetCurrentPosition` did
  not seek and `Play` discarded the position it was given; the fixed-point
  source position also overflowed past 65,535 frames. Its regression compiles
  the real mixer against the real device rather than a copy of either —
  *[@NoRain211](https://github.com/NoRain211)* (#24)
- **20 more kernel ordinals routed** (SMBus, PCI config space, IRQL, EEPROM
  save, semaphores, FP-state save/restore) and the memory-model corrections
  behind them: allocator bridges answering from the guest heap instead of
  returning a host pointer the title truncates to four bytes, guest-width
  writes in `RtlInitUnicodeString` and `ObReferenceObjectByName`, 64-bit
  returns split across `g_eax`/`g_edx`. 170 of 371 ordinals routed, and every
  ordinal Half-Life 2 was hitting unbridged now answers —
  *[@DarthSidious666](https://github.com/DarthSidious666)* (#25)
- **The macOS build path**, with `mach/mach.h` for the memory queries and
  honest `TODO`s where Darwin has no equivalent — macOS has no
  `MAP_FIXED_NOREPLACE`, and plain `MAP_FIXED` would unmap whatever is already
  there — plus `xbox_wcslen` for the 16-bit Xbox `WCHAR` —
  *[@dplewis](https://github.com/dplewis)* (#20)

**Diagnostics**, because each of the above cost a day of looking in the wrong
place first: per-lock acquire/release tracing by address (`RECOMP_CS_TRACE_CRT`),
a watch on one lock with a guest backtrace (`RECOMP_CS_WATCH`), the guest call
site of a contended lock's holder, `RECOMP_WORKERS=inline` to answer whether a
bug needs two threads, and a failed file open that names its Win32 error rather
than only its NTSTATUS.

**Also:** `MmAllocateSystemMemory` bridged (page-aligned and zeroed, as the
console's page allocator returns), a TIB per guest thread, `lock`-prefixed
atomics, and the guest's own critical sections actually doing something —
they had been a no-op, which no title had noticed until one ran two threads
through a CRT that cares.

### v0.7.1 — *"Non-Local"* (September 2026)

*Contributed work, plus what a system application asks for that a game does not.*

**Contributed.**

- **`ReleaseMutex` reported success for a release it never performed** — the
  POSIX shim returned `TRUE` unconditionally, so a thread releasing a mutex it
  did not own got success and `NtReleaseMutant` handed `STATUS_SUCCESS` back to
  the guest. The guest then ran on believing a still-held mutex was free. Also
  adds the missing `ERROR_NOT_OWNER` and sets `ERROR_INVALID_HANDLE` on the
  bad-handle path — *[@dplewis](https://github.com/dplewis)* (#18)
- **D3D8 texture translation**, 4,096 lines and the largest single contribution
  to that layer. All 66 Xbox `D3DFMT_*` formats mapped to DXGI, cube textures as
  a `Texture2DArray` with per-face unswizzle, volume textures as `Texture3D`
  with 3D Z-order unswizzle, and software channel conversion for the formats
  with no direct DXGI equivalent. Ships `tests/d3d8_smoke`, which builds the real
  `d3d8_resources.c` against stub device accessors so the format tables are
  checkable without a D3D11 device. The same PR took hardcoded *Burnout 3*
  strings out of the tools and the Linux default paths —
  *[@DarthSidious666](https://github.com/DarthSidious666)* (#17)

Generated-code banners now prefer the title read from the XBE header, with
`--game-name` as an explicit override — the two mechanisms arrived from
different directions in the same release and both are worth having.

**The Xbox Dashboard reached its frame loop**, which meant finding four things
between a title and a first visible frame, none of them in the title:

- **Worker thread stacks were never reclaimed.** The pool counted threads ever
  created rather than threads alive, so a title that cycles workers exhausted it
  and `PsCreateSystemThreadEx` began running them *inline* — which deadlocks
  rather than slows, because the worker finishes before its caller reaches the
  wait it was going to be signalled from.
- **`0xFF000000` was not mapped.** The MCPX span stops one page short of the
  flash ROM, so an access that is ordinary on hardware was a hard fault. Backed
  as plain memory like the NV2A and MCPX apertures.
- **The pushbuffer survey read the wrong memory.** `DMA_PUT` holds a physical
  address and `nv2a_pb_scan` takes guest VAs, so it walked low memory and
  reported a confident inventory of nothing while the title was submitting
  methods all along.
- **The framebuffer window only ever opened from `AvSetDisplayMode`**, so a
  title that draws before setting a display mode got no window however much it
  rendered. The pushbuffer executor opens it now, when a clear has just proved a
  surface address is real.

`RECOMP_WATCHDOG_SECS` also did nothing in any project copied from the template,
because `xbox_WatchdogStart()` is the host's to call and the template never
called it — the one diagnostic that separates a hang from slowness, silently
inert while appearing to be set.

**`tools.split`** — one byte-exact `.s` per function, for decompilation rather
than recompilation. The bytes are `db` directives and the disassembly is the
comment beside them, because x86 has multiple encodings per mnemonic and
reassembling a listing produces code that runs identically and does not *match*.
Verified against the binary: 2,254 of 2,254 functions in the Xbox Dashboard's
`.text` are byte-identical, including the ones with MSVC switch tables parked
mid-body. See [docs/DECOMP.md](docs/DECOMP.md).

**Fixed for new users**, all three from people reporting where they got stuck:
`recomp_types.h` is now written into `--gen-dir` by the pipeline instead of
living only in `templates/runtime/`; `tools.disasm` names the analysis JSON it
wants and the command that writes it; the README's own quick start ran
`tools.xbe_parser` with no `--json`, which is why the next step could not find
it. The project template also could not link, defining three ICALL globals the
runtime already owns.

### v0.7.0 — *"Non-Local"* (August 2026)

*Control flow that leaves a function without returning from it, and the three
places the toolkit got that wrong.*

**Non-local jumps.** A recompiled function is a real C function, so restoring
the guest's `esp` is only half of a `longjmp`: the abandoned frames are still on
the native stack, and control returns into them once the resume point finishes.
Each guest `jmp_buf` is now paired with a native one taken at the `setjmp` call
site — the only place a native `setjmp` is valid — and the guest `longjmp`
becomes a native one, so the frames actually unwind. The CRT's pair is found by
the `"VC20"` cookie MSVC stamps into every `jmp_buf`. On the title tested this
turned a correctly caught image-loader exception, which had been re-entering the
decoder on a dead frame and looping forever, into a clean unwind.

**Frameless callees inherited a dead frame.** A function with no prologue of its
own reads `ebp` through `g_seh_ebp`, but only tail jumps and the SEH helpers
ever wrote it — so one reached by an ordinary call got whatever frame the last
tail jump left behind. It is now published wherever `g_ebp` is. `setjmp` was
saving that stale frame into the buffer, so the `longjmp` that should have
resumed a catch restored a frame two calls dead.

**The `fs:` segment prefix was dropped**, putting the TIB at guest address 0 —
the same address a null pointer dereferences. Two things went wrong there and
both were silent: a null check written as `cmp byte [ecx], 0` read the exception
chain head's `0xFF` and decided the pointer was fine, and a store through a null
pointer overwrote that head instead of faulting. Segment overrides are now
recorded and based at `XBOX_FS_BASE`, which leaves page zero free —
`RECOMP_TRAP_NULL=1` then makes a null dereference fault where it happens
instead of surfacing hundreds of steps later as a NaN.

**Kernel exports that existed but were never dispatched.** `RtlUnwind`,
`XeLoadSection`/`XeUnloadSection` and `NtSuspendThread` all had implementations
and no entry in the bridge table, which is worse than an outright stub: each
returned success without doing anything. `NtSuspendThread` was the costly one —
a worker that parked itself never stopped, and spun through 289 million kernel
calls while the title believed it was idle. After bridging: 9,789.

**MCPX APU never started.** The frame thread idles on `pause_requested`, which
init sets and *only the test tone* ever cleared, so a title that enabled the APU
through `NV_PAPU_SECTL`/`FECTL` got an APU that stayed asleep. Writing those
registers now resumes it.

**Instructions.** `cvtps2pi` / `cvttps2pi` implemented — 36 of them sat inside
one title's WMV decoder as no-op comments.

**Diagnostics**, because a recompiled title offers no debugger and no printf:

- `tools/stackwalk.py` — guest backtraces from a stack dump. The native stack
  shows only whichever translated function is spinning; the guest stack still
  carries a return site for every guest frame.
- `RECOMP_WATCHDOG_SECS` — dumps the guest call stack when a title stops making
  progress, which is otherwise indistinguishable from working.
- `RECOMP_TRACE_ARGS` / `RECOMP_TRACE_DEREF` — stack arguments and one level of
  pointer dereference at each traced entry. Registers alone will not tell you
  which argument arrived null.
- `RECOMP_PEEK` / `RECOMP_PEEK_CHAIN` — read guest dwords, or walk a pointer
  chain, without a run per level.
- `RECOMP_WATCH_VA` — hardware watchpoint on a guest address, generalised from a
  single hardcoded one.
- `RECOMP_TRACE=pb_scan` / `RECOMP_PB_EXEC` (on by default; `=0` turns it
  off) — survey a title's NV2A pushbuffer and execute it. The survey ranks what is *not*
  implemented, so the remaining work is a list rather than a guess.
- `RECOMP_FB_WINDOW` — a window on the guest framebuffer. Nothing else scans it
  out, so however much of the GPU works, none of it is observable without this.

**Fixed:** duplicate trace symbols broke the link for any title defining its own
`recomp_trace_*`; they now live once in the kernel.

### v0.6.0 — *"Credit Where Due"* (August 2026)

*The first release with contributors other than the maintainer, and the
housekeeping that should have been in place before there were any.*

**Correctness — the silent kind.** Every fix here produced C that compiled,
linked, ran, and was wrong, with no lifter warning anywhere.

- **Conditional tail calls skipped the frame bridge** — `jcc` to a known
  function entry is a tail call, but only the unconditional form emitted the
  bridge, so the taken edge ran with the caller's frame still live. 8,263 call
  sites across 5,426 functions on the title tested — *[@NoRain211](https://github.com/NoRain211)* (#7)
- **Indirect calls read their target after the return-address push**, so
  `call [esp+X]` resolved from the wrong slot — *[@NoRain211](https://github.com/NoRain211)* (#7)
- **`repe cmpsb` / `repne scasb` folded their flags to a literal 1**, so every
  `memcmp`/`strcmp`-shaped loop in the CRT reported "equal" regardless of
  input — *[@NoRain211](https://github.com/NoRain211)* (#8)
- **`NEG` carry was dropped before a non-adjacent `SBB`/`ADC`**, which is the
  standard 64-bit subtract and sign-extend idiom — *[@NoRain211](https://github.com/NoRain211)* (#8)
- **Signed compares evaluated at 32 bits regardless of operand width**, so the
  sign bit of an 8- or 16-bit operand was never in the right place — *[@NoRain211](https://github.com/NoRain211)* (#8)
- **Packed SSE was lifted as a scalar `float`** — `movaps`/`movups` moved 4 of
  16 bytes and dropped the upper three lanes (18,439 moves), and packed
  arithmetic had no pattern at all (561 operations dropped) — *[@NoRain211](https://github.com/NoRain211)* (#9)
- **904 x87 instructions across 28 mnemonics lifted to comments**, desynchro-
  nising the FPU stack from that point on; `FNSTCW`/`FNSTSW` were comments too,
  so every `fcom`-derived parity test read a hardcoded `true` (1,326 sites) — *[@NoRain211](https://github.com/NoRain211)* (#9)
- **XMM was a function-local**, so a value written in one lifted block and read
  in the next was lost — *[@NoRain211](https://github.com/NoRain211)* (#10)

**Pipeline**

- **`tools/abi_analysis` now exists.** `tools.recomp` had always looked for
  `abi_functions.json`, warned when it was missing, and then fallen back to
  cdecl / 0 params / int-or-void for *every* function — because the tool meant
  to produce that file was never written. Recovers calling convention
  (including thiscall), parameter count from the `ret` immediate, return-type
  hints and frame shape — *[@DarthSidious666](https://github.com/DarthSidious666)* (#6)
- **The SSE runtime.** The lift in #9/#10 emitted 28 `XMM_*` helpers that
  nothing defined. Added `RecompXmm` plus lane-wise implementations, verified by
  compiling real lifter output under MSVC and checking the cases where x86
  disagrees with naive C — `MINPS` returning its second operand on a tie,
  `ANDNPS` being `~dst & src`, `CMPNEQPS` being the unordered form.
- **The research branch merged back**: per-title SEH detection, the
  function-boundary fix, operand-aware x87, the MS Ficl/Fission study, XISO
  redump support, and indirect-call feedback.

**Project**

- **[CONTRIBUTORS.md](CONTRIBUTORS.md)** — including the people who only ever
  filed an issue. [@Tiptup300](https://github.com/Tiptup300) (#1) found that
  every documented getting-started step was broken, on Linux; that report is why
  the pipeline was fixed *and* why this repository has a LICENSE file at all.
  [@M0RSM4LLEO](https://github.com/M0RSM4LLEO) (#2) reproduced it with the
  detail that made it actionable.
- **LGPL compliance.** The xemu-derived APU and NV2A sources always carried
  their notices, but the repository shipped no `NOTICE` and no copy of the
  licence. Both now present, with every affected file listed against the
  copyright it actually carries.
- **The test suite actually runs.** A bare import in `tools/symbols` aborted
  pytest collection for the whole tree, so `pytest tools/` executed nothing.
  Now 141 tests.
- **Differential conformance testing** (`tools/conformance`) — assembles each
  snippet with MSVC, lifts the bytes, and runs the lifted C against the original
  instructions on the real CPU over **2,043 input vectors** covering integer
  results, the x87 stack (values *and* depth) and all four SSE lanes. Adapted
  from ps3recomp's methodology, but stronger here: we target x86 and run on
  x86, so the oracle is the hardware rather than a model of it. It found three
  live bugs, all of which the existing string-comparison tests passed:
  - **`fxch st(i)` was a silent no-op** — Capstone reports `fxch` with both
    operands, `(st(0), st(i))`, and it is the only x87 form that does, so the
    handler picked up the implicit `st(0)` and swapped st0 with itself.
  - **`stc`/`clc`/`cmc` were unimplemented**, so the carry a following
    `adc`/`sbb` read kept whatever the last arithmetic left in it.
  - **`fnstsw` did not model TOP** (status bits 11–13, AH bits 3–5) and the
    `ax` form wrote only AH rather than all of AX.
- **Whole-function conformance** — a second phase compiles a C corpus with
  `/O2 /arch:IA32` (Pentium III: SSE1, no SSE2, like the real hardware), lifts
  the machine code back through the full `FunctionTranslator`, and runs it
  against the original. Testing what the optimiser emits rather than what
  someone thought to write down found two more:
  - **Flag state followed address order, not control flow.** A `jcc` consuming
    a `cmp` from a non-adjacent block inherited the flags of whatever sat above
    it in memory — usually an `add`, which clobbers them. State now propagates
    along predecessor edges, and only when every predecessor agrees.
  - **`js`/`jns` evaluated the sign at 32 bits**, so after an 8- or 16-bit
    `test` every value with the top bit set looked positive. The same width bug
    the signed compares had; these two were missed at the time.
  - **`bt`/`btr`/`bts`/`btc` were unhandled** — 386 instructions, lifted to a
    comment, so the bit was silently left alone. Surfaced once the corpus began
    lifting the CRT's float-to-int helper, which uses `btr` on the x87 control
    word.

  The corpus lifts from a **linked image**, so jump tables, `.rdata` float
  constants and calls to CRT helpers all work — `__allmul` is lifted and
  verified alongside the corpus itself.
- **Conformance against a real title** (`--xbe path/to/default.xbe`) — Xbox
  code is 32-bit x86 and the harness is a 32-bit x86 process, so a game's own
  machine code can be *executed* as the oracle: map the XBE where it was linked
  for, call one of its functions, run the lifted C over the same arguments, and
  compare. Candidates are picked mechanically (no calls, no invented pointers,
  plain `ret`, nothing lifting to a comment), so what gets compared is provably
  safe to run. Verified clean on Burnout 3, Conker, Crimson Skies and Blood
  Wake. No game files are included or needed for the rest of the suite.

  It found that **`fnstsw` did not model C2, the unordered bit**. An x87 compare
  against a NaN sets C3, C2 and C0 together, and `fucompp; fnstsw ax; test
  ah,44h; jp` is how this era's CRT asks "is this a NaN" — reporting "equal"
  answered *no* every time, sending every float classification in a title down
  the wrong branch. Found by running Crimson Skies' own float classification
  against itself.

  Totals: **2,599 snippet vectors, 211 whole-function vectors**, plus per-title
  runs (Burnout 3: 37 functions / 161 vectors clean).

### v0.5.0 — *"Fall-Through"* (July 2026)

- **Fall-through into the next function was dropped.** When the disassembler
  splits a straight-line run of code at an internal branch target, the earlier
  function often ends by falling through into the next — which x86 executes. The
  lifter emitted nothing, so the body ended and skipped the next function's
  shared epilogue: an esp leak that corrupted callee-saved registers.
  **4,587 of 35,286 functions in Burnout 3** had this shape.
- **Per-title SEH detection.** `__SEH_prolog`/`__SEH_epilog` addresses were
  hardcoded to one game's CRT, so on every other title the `ebp` read-back was
  never emitted. Found by signature now.
- Halo bring-up: debug-build symbol recovery, per-target memory map, x87
  correctness, and seven misrouted kernel ordinals.

### v0.4.0 — *"Portable"* (May 2026)

- **Cross-platform layer with an OpenGL D3D8 backend** beside the Windows D3D11
  path, POSIX path handling, and Linux build deps. Builds with GCC/Clang.
- **`ghidra_naming` (optional)** — headless Ghidra FidDb pass recovers real
  CRT/XDK symbol names from a stripped XBE. The core pipeline still needs no
  disassembler.

### v0.3.0 — *"Fixed Function"* (March 2026)

- **Full multi-texture fixed-function pipeline** — 4-stage blending with all
  D3D8 operations and full `D3DTA` argument resolution, 4 samplers per draw.
- **Hardware T&L lighting** — up to 8 lights with materials, global ambient,
  specular, and world-space normal transform; Blinn-Phong with attenuation and
  spotlight cones.
- **Vertex fog** (linear/exp/exp2) and a **4MB DrawPrimitiveUP ring buffer**
  that removes per-call buffer create/destroy.
- **`--seed-functions`** for iterative disassembly on stripped binaries.

### v0.2.0 — *"Programmable"* (March 2026)

- **NV2A register combiner pixel shaders** — full 8-stage plus final combiner
  translated to HLSL at runtime, with a 128-entry cache.
- **NV2A programmable vertex shaders** — 128-bit microcode parser and HLSL
  generator covering all 14 MAC and 8 ILU operations, 192 constant registers,
  and relative addressing.
- **Texture unswizzling** — Xbox Z-order (Morton) to linear.
- **NV2A PGRAPH → D3D11 translator**, push buffer method interception.
- **EEPROM / AV pack / SMBus** so games can query region, language, video
  standard and hardware info.

### v0.1.0 — *"First Light"* (March 2026)

Initial public release: XBE parser, x86 disassembler and function detector,
library-function identifier, the x86 → C recompiler, and the runtime libraries
(kernel, D3D8, DirectSound, APU, NV2A, input), extracted from the Burnout 3
bring-up that started it.

## References

- [XBE File Format](https://xboxdevwiki.net/Xbe) — Xbox Dev Wiki
- [Xbox Kernel Exports](https://xboxdevwiki.net/Kernel) — Xbox Dev Wiki
- [NV2A GPU](https://xboxdevwiki.net/NV2A) — Xbox GPU documentation
- [Xbox Architecture](https://www.copetti.org/writings/consoles/xbox/) — Copetti's deep dive
- [N64Recomp](https://github.com/N64Recomp/N64Recomp) — Static recomp for N64 (MIPS→C)
- [XenonRecomp](https://github.com/hedge-dev/XenonRecomp) — Static recomp for Xbox 360 (PPC→C)
- [RexGlueSDK](https://github.com/rexglue/rexglue-sdk) — Xbox 360 recomp runtime (Xenia as link-time library)
- [Cxbx-Reloaded](https://github.com/Cxbx-Reloaded/Cxbx-Reloaded) — Xbox emulator (dynamic recomp)
- [xemu](https://github.com/xemu-project/xemu) — Xbox emulator (LLE)
