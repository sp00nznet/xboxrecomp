# How It Works

> **Level:** Beginner · **Read:** 5 min · New words? See the [[Glossary]].

**Short version:** Python tools read the Xbox game's x86 code and write it out as C. That C is compiled together with xboxrecomp's runtime libraries, which stand in for the Xbox hardware and kernel.

## The pipeline

**XBE → parse → find functions → label libraries → calling conventions → lift to C → build with the runtime libraries → native `.exe`**

Each step is one tool. See [[Tools]].

## The runtime libraries

Your game links these. No emulator runs.

| Library | Stands in for |
|---|---|
| `xbox_kernel` | Xbox kernel → host OS (all 371 ordinals routed). Also the NV2A pushbuffer executor |
| `xbox_d3d8` | Xbox D3D8 → D3D11 (Windows) or OpenGL 3.3 (Linux/macOS) |
| `xbox_dsound` | DirectSound → software mixer |
| `xbox_apu` | MCPX audio chip (from xemu, LGPL) |
| `xbox_nv2a` | NV2A GPU registers and push buffer |
| `xbox_input` | Gamepad → XInput / SDL; keyboard as pad 1 |
| `xbox_usb` | USB host controllers, so the game finds a pad |
| `xbox_video` | Movie playback (Media Foundation on Windows) |

Full detail: [src/README.md](https://github.com/sp00nznet/xboxrecomp/blob/main/src/README.md).

## Key ideas

- **Registers are globals.** `eax`, `esp` and friends are thread-local variables. Every lifted function is `void f(void)`. → [register-model.md](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/technical/register-model.md)
- **Xbox memory at Xbox addresses.** 64 MB is mapped at the original addresses, plus mirror views that alias the same pages. Uses `CreateFileMapping`, not `VirtualAlloc` (that only copies). → [memory-layout.md](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/technical/memory-layout.md)
- **Indirect calls go through a table.** `call [eax+0x10]` has no target at compile time. `RECOMP_ICALL` looks the address up: manual overrides first, then the generated dispatch table, then the kernel bridge. The hardest 10% of any port. → [indirect-calls.md](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/technical/indirect-calls.md)
- **Kernel calls are bridged.** Each kernel import gets a fake address that routes to a `bridge_*` function. → [kernel-replacement.md](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/technical/kernel-replacement.md)
- **Graphics are translated.** D3D8 fixed-function and NV2A shaders become HLSL/GLSL, or the pushbuffer is executed directly. → [d3d-translation.md](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/technical/d3d-translation.md), [pushbuffer-executor.md](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/technical/pushbuffer-executor.md)
- **SEH is detected and bridged.** → [seh-handling.md](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/technical/seh-handling.md)

## Boot order (template `main.c`)

1. Install the crash handler
2. Load the XBE (kept in memory)
3. `xbox_MemoryLayoutInit` — map sections
4. `xbox_kernel_init` — fill the kernel thunk table
5. `xbox_path_init`, `xbox_kernel_bridge_init`
6. Set `g_esp` to the top of the Xbox stack
7. `recomp_dispatch_init()`
8. Call the game's entry point

## Why not just emulate?

- Native speed, no interpreter
- Output is readable C you can patch and mod
- Portable to any platform with a C compiler
- A self-contained binary is good preservation

Microsoft did this first, for 360 back-compat. Study of their recompiler: [ms-fusion-recompiler.md](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/technical/ms-fusion-recompiler.md).
