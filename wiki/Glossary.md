# Glossary

> **Level:** Everyone · **Use:** reference

| Term | Meaning |
|---|---|
| **XBE** | Xbox executable file. Usually `default.xbe` |
| **XDK** | Xbox Development Kit. Its libraries (D3D8, DSOUND, XAPI) are linked into every game |
| **XISO** | Xbox disc image format |
| **VA** | Virtual address. "Xbox VA" = address as the game sees it |
| **RVA** | Address relative to the start of the image |
| **Lifting** | Turning machine code into C |
| **Lifter** | The tool that lifts (`tools/recomp`) |
| **Static recompilation** | Translating the whole program ahead of time, not while it runs |
| **Guest / host** | Guest = the Xbox game. Host = your PC |
| **ICALL** | Indirect call: a call whose target is only known at runtime |
| **Dispatch table** | Sorted list of every lifted function, used to resolve ICALLs (`recomp_dispatch.c`) |
| **Manual override** | Your hand-written replacement for a lifted function (`recomp_manual.c`) |
| **Stub** | A function that just returns, to skip something |
| **Seed** | An address you tell disasm "this is a function" (`--seed-functions`) |
| **gap_prologue** | Disasm guess that finds functions in gaps by their prologue. Can be wrong |
| **Kernel ordinal** | Number of an Xbox kernel function (1–379ish). Games import by number |
| **Thunk table** | List of kernel imports in the XBE, filled in at boot |
| **Bridge** | xboxrecomp function that answers one kernel ordinal (`bridge_*`) |
| **NV2A** | The Xbox GPU |
| **Pushbuffer** | Command queue the game fills for the GPU |
| **MCPX / APU** | The Xbox audio chip |
| **AC'97** | Audio codec. Some games skip init if it isn't "ready" |
| **DirectSound (DSOUND)** | The XDK's sound library. Crashes at start if the audio codec doesn't answer (`RECOMP_AC97_READY`) |
| **Vblank** | The moment the TV finishes drawing a frame (60 per second). Games time their frames on it |
| **Semaphore (GPU)** | A number in memory the GPU bumps when it finishes work. D3D waits on it |
| **Bink / XMV / Sofdec** | Movie formats games use for intros (`.bik`, `.xmv`, `.sfd`) |
| **Splash screen** | A logo or legal screen shown before the title screen |
| **Watchdog** | Runtime helper that reports where the game is stuck when nothing happens for N seconds (`RECOMP_WATCHDOG_SECS`) |
| **Chunk** | One generated C file (`recomp_NNNN.c`). The lifter splits the game into many |
| **/Od** | MSVC flag: no optimisation. Compiles a huge file in minutes instead of hours |
| **Security sector** | Part of the disc the Xbox reads to check the disc is real. `RECOMP_DVD_STRUCTURE` ([PR #427](https://github.com/sp00nznet/xboxrecomp/pull/427), not merged yet) answers it |
| **D3D device pointer** | The game's global that holds D3D's device. `tools.d3d_wait` ([PR #442](https://github.com/sp00nznet/xboxrecomp/pull/442), not merged yet) finds it for `RECOMP_D3D_DEVICE` |
| **GPU wait (fence)** | D3D waiting for the GPU to finish its work. With no real GPU it waits forever, unless the runtime answers |
| **RenderWare** | Popular engine on Xbox (Burnout, GTA, THPS) |
| **LTCG** | Link-Time Code Generation. Makes odd calling conventions |
| **CRT** | C runtime library (`memcpy`, threads, heap) linked into the game |
| **SEH** | Structured Exception Handling (`__try/__except`) |
| **VEH** | Vectored Exception Handler. The runtime's crash handler |
| **TIB** | Thread Information Block, reached through `fs:` |
| **Mirror view** | A second address that shares the same memory (Xbox RAM repeats every 64 MB) |
| **ABI** | Calling convention: which registers and stack a function uses |
| **Conformance test** | Checks lifted C against the real CPU |
| **Game repo** | Your own repo for one game, made from `templates/new-game` |
| **Submodule** | A Git repo inside another. Your game repo holds xboxrecomp this way |
| **Opt-in** | Nothing goes upstream unless you choose it, file by file |
| **Env var / E.V. / switch** | A `RECOMP_*` environment variable that turns on something a game needs. Off unless set. List: [[Environment Variables]] |
| **recomp.env** ([PR #441](https://github.com/sp00nznet/xboxrecomp/pull/441), not merged yet) | A game's switch file: one `KEY=VALUE` per line, read when the exe starts |
| **env_probe** | Tool that tries switches one by one and keeps the ones that get the game further (`tools.env_probe`) |
