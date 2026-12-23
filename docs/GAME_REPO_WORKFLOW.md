# Game Repo Workflow (read this first)

> [!IMPORTANT]
> **Your game goes in its OWN repo. Never commit game work to xboxrecomp.**
> xboxrecomp stays game-agnostic. Your overrides, game-only patches and notes live in your game repo.
> The generated C and the game's files sit in that folder too, but git leaves them out (see its `.gitignore`).
> SDK fixes go to *your fork* of xboxrecomp, then back upstream as an opt-in pull request.

```
  sp00nznet/xboxrecomp  <-- pull request (opt-in, generic fixes only)
          ^
          |  fork
  YOU/xboxrecomp  (your fork)
          ^
          |  git submodule at xboxrecomp/
  YOU/my-game-recomp  (your game repo: template + your own code)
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
   git add -A
   git status                    # look before you push: no game files in this list
   git commit -m "init" && git push -u origin HEAD
   ```

   `game/`, `game_files/`, `*.xbe`, `*.iso` and the generated C (`src/recomp/gen/`) are in the template's `.gitignore`. Keep the game's files in one of those two folders and they stay on your PC.

5. **Fixed something in the SDK?** Do it inside `xboxrecomp/` (the submodule), on a branch:

   ```bash
   cd xboxrecomp
   git checkout -b fix/my-kernel-import
   # edit, test, commit
   git push -u origin fix/my-kernel-import      # goes to YOUR fork
   ```

   Open a pull request from that branch to `sp00nznet/xboxrecomp`, following [CONTRIBUTING.md](../CONTRIBUTING.md). Then commit the new submodule pointer in your game repo, so the game builds against your fix today.

6. **Cloning your game repo on another PC?** Use `git clone --recursive`, or run `git submodule update --init` after a plain clone. Without it `xboxrecomp/` is empty and the build falls back to `../xboxrecomp`.
7. **Getting newer SDK changes:** click "Sync fork" on your fork's GitHub page, then in the game repo run `git submodule update --remote xboxrecomp` and commit the new pointer.

Rule of thumb: **if the change names a game, it stays in the game repo. If it helps every game, PR it.**
