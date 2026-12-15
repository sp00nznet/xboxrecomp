# Game Repo Workflow

> **Level:** Beginner · **Read:** 5 min

> [!IMPORTANT]
> **Your game goes in its OWN repo. Never commit game work to xboxrecomp.**
> xboxrecomp stays game-agnostic. Each game is an opt-in project built from [`templates/new-game`](https://github.com/sp00nznet/xboxrecomp/tree/main/templates/new-game).

## The layout

```
  sp00nznet/xboxrecomp   <-- pull request (opt-in, generic fixes only)
          ^
          |  fork
  YOU/xboxrecomp         (your fork)
          ^
          |  git submodule at xboxrecomp/
  YOU/my-game-recomp     (your game repo: template + your own code)
```

## What goes where

| In your game repo | In xboxrecomp (via your fork) |
|---|---|
| Generated C (`src/recomp/gen/`): stays on your PC, git skips it | Lifter fixes |
| `recomp_manual.c` overrides | New kernel imports |
| Game-only patches and notes | Runtime fixes (D3D, audio, input) |
| Anything that names your game | Docs and tests that help every game |

**Rule of thumb: if it names a game, it stays in the game repo. If it helps every game, PR it.**

Never upload game files (XBEs, disc images, assets). You must own the game.

## Set it up

1. **Fork** [xboxrecomp](https://github.com/sp00nznet/xboxrecomp) (Fork button, top right).
2. **Make an empty repo** for your game, e.g. `my-game-recomp`. Private is fine.
3. **Clone your fork** and copy the template:
   ```
   git clone https://github.com/YOU/xboxrecomp.git
   cp -r xboxrecomp/templates/new-game my-game-recomp
   ```
   Windows cmd: `xcopy /E /I xboxrecomp\templates\new-game my-game-recomp`
4. **Link your fork as a submodule** and push:
   ```
   cd my-game-recomp
   git init
   git submodule add https://github.com/YOU/xboxrecomp.git xboxrecomp
   git remote add origin https://github.com/YOU/my-game-recomp.git
   git add -A
   git status
   git commit -m "init" && git push -u origin HEAD
   ```
   **Read what `git status` prints before you commit.** No game files may be in that list. Keep them in `game/`: git skips that folder, and `*.xbe` and `*.iso` too.
5. **Point CMake at it.** In `CMakeLists.txt`, set the project name and `XBOXRECOMP_DIR` to `${CMAKE_CURRENT_SOURCE_DIR}/xboxrecomp`.

## Using xboxrecomp-cli?

Make your `game.toml` with [xboxrecomp-cli](https://github.com/apexJCL/xboxrecomp-cli). Point `--toolkit-url` at **your fork** so the CLI builds against it. See [[xboxrecomp CLI]].

## Fixed something in the SDK?

1. Work inside `xboxrecomp/` (the submodule), on a branch:
   ```
   cd xboxrecomp
   git checkout -b fix/my-kernel-import
   # edit, test, commit
   git push -u origin fix/my-kernel-import
   ```
2. Open a pull request to `sp00nznet/xboxrecomp`. Follow [[Contributing]].
3. In your game repo, commit the new submodule pointer. Your game uses the fix today.

## Other PCs and updates

- **Cloning on another PC:** `git clone --recursive`, or `git submodule update --init` after a plain clone.
- **Getting new SDK changes:** click **Sync fork** on GitHub, then in the game repo:
  ```
  git submodule update --remote xboxrecomp
  ```
  and commit the new pointer.

## Opt-in contributions

Nothing from your game repo goes upstream unless **you** pick it. You choose each file in a pull request. Generic code only.
