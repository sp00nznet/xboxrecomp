# Contributing

> **Level:** Everyone · **Read:** 3 min

**Best thing you can do: try a new game and report what breaks.** Full guide: [CONTRIBUTING.md](https://github.com/sp00nznet/xboxrecomp/blob/main/CONTRIBUTING.md).

## The rules

1. **Game work stays in your game repo.** See [[Game Repo Workflow]].
2. **Only generic fixes go to xboxrecomp.** If it names a game, it does not belong here.
3. **Every file you send is opt-in.** Pick each file on purpose.
4. **Fork, branch, pull request.** Never push to someone else's `main`.
5. **Your own code, or MIT-compatible.** No code from GPL projects (Cxbx-Reloaded, GPL parts of xemu). Reading them to learn is fine; copying is not.
6. **No game files.** No XBEs, disc images or assets.

## How to send a fix

1. Make the fix inside your game repo's `xboxrecomp/` submodule, on a branch.
2. Run the tests:
   ```
   py -3 -m pytest tools/
   py -3 -m tools.conformance
   ```
3. Push to your fork. Open a pull request to `sp00nznet/xboxrecomp`.
4. Say what you changed and which game you tested.

## Good places to help

- **Kernel imports** — stderr shows `[KERNEL] WARNING: no bridge for ordinal N`? Implement it in `src/kernel/`. Then wire it up in `src/kernel/kernel_bridge.c`: a `bridge_…` function, a case in `bridge_for_ordinal()`, and its argument size in `stdcall_args_for_ordinal()`. (Upstream CONTRIBUTING.md still says `kernel_thunks.c`; that's the old table.)
- **Lifter** (`tools/recomp/lifter.py`) — SSE, x87 edge cases, jump tables. Fixed a lift? Add a test case.
- **Runtime** — D3D8 states, audio, NV2A, input.
- **Formats** — document any Xbox file format you figure out.

## Bug reports

Open an issue with:
- game name
- crash log / ICALL failures
- steps to reproduce

A good bug report counts as a contribution. You get listed in [CONTRIBUTORS.md](https://github.com/sp00nznet/xboxrecomp/blob/main/CONTRIBUTORS.md).

## Code style

C11, 4 spaces, no tabs, `stdint.h` types, no new runtime dependencies. Comments say *why*.
