# xboxrecomp-cli (`xbr`) and game.toml

> **Level:** Beginner · **Read:** 6 min

**Use [xboxrecomp-cli](https://github.com/apexJCL/xboxrecomp-cli) to make and manage your `game.toml`.** It is the optional front end for xboxrecomp, by [@apexJCL](https://github.com/apexJCL). It lives outside the xboxrecomp repo and tracks its tags.

The manual pipeline in [[Getting Started]] still works and stays the documented route. `xbr` wraps the same steps.

## What it does

- **`xbr new`** reads your dump, copies `templates/new-game` with the constants filled in (title, title ID, entry point), and writes a starter `game.toml`
- **Pinned toolchain** — CLI, toolkit, CMake, Ninja, llvm-mingw pinned by tag/commit, so every PC builds the same
- **One command pipeline** — `./mygame all` runs analyze, recomp and build
- **Cross-builds** — Windows `.exe` from macOS, Linux or Windows (no Visual Studio); Steam Deck via Proton; native macOS
- **Packaging** — installers and bundles for your own computers
- **Player wizard** — a small app so players who own the game build it themselves
- **No game data** — nothing it publishes holds game files

## What `game.toml` is

One file at your game repo's root that describes the game: name, slug, XBE title ID, pinned CLI + toolkit, pipeline options, packaging. Every key: [manifest.md](https://github.com/apexJCL/xboxrecomp-cli/blob/main/docs/manifest.md).

The CLI writes it **once** (`xbr new`) and never again. After that you edit it.

## Start a port with xbr

You need [uv](https://docs.astral.sh/uv/) 0.5.31+, git and Python 3.9+.

1. Make the workbench, pinned to **upstream** xboxrecomp:
   ```
   uvx --from git+https://github.com/apexJCL/xboxrecomp-cli xbr new mygame --xbe /path/to/game.iso --toolkit-url https://github.com/sp00nznet/xboxrecomp.git --toolkit-branch main
   ```
   Or pin **your fork** (see [[Game Repo Workflow]]): use your fork's URL in `--toolkit-url`.
2. Go in: `cd mygame`
3. Import your dump: `./mygame import /path/to/game.iso`
4. Fetch the pinned tools: `./mygame setup`
5. Run the pipeline: `./mygame all`

On Windows type `mygame` (cmd) or `.\mygame` (PowerShell).

> [!NOTE]
> Without `--toolkit-url`, `xbr new` pins **apexJCL's toolkit fork** (adds the D3D11/Metal renderers and macOS host). `./mygame doctor` tells you what the pinned toolkit has.

## Already have a game repo?

To add a `game.toml` to a project made from the template, from the xboxrecomp root:
```
py -3 -m tools.new_game ../mygame --toml
```
It follows `xbr new`'s schema. Fill in the title ID and pins before using the CLI. Prefer `xbr new` for a fresh port.

## Common commands

| Command | Does |
|---|---|
| `./mygame doctor` | What this PC has and what to do next |
| `./mygame analyze` / `recomp` | Pipeline stages |
| `./mygame build [windows\|macos]` | Incremental build |
| `./mygame package <target>` | Private bundle: `windows`, `steamos`, `macos` |
| `./mygame fingerprint` | Is this dump known, modded, or another region? |
| `./mygame clean` | Free disk space |

All commands: [commands.md](https://github.com/apexJCL/xboxrecomp-cli/blob/main/docs/commands.md).

## Common CLI errors

| Message | Fix |
|---|---|
| `no uv 0.5.31+ on PATH` | Install uv, open a new shell |
| `gen/ is stale` | You changed the lifter, seeds or `recomp_manual.c`. Run `./mygame analyze && ./mygame recomp` |
| `title ID 0x… is not …` | Wrong dump in `game_files/`, or `xbe.title_id` still `0` |
| `the template changed` | The toolkit template moved; the message says the line to edit by hand |
| `implicit declaration of function 'recomp_dispatch_init'` | Old template: add `extern int recomp_dispatch_init(void);` to `src/main.c` |
| Windows: path error deep in build | Path too long. Move to `C:\g\<slug>` and enable long paths |
| `llvm-mingw … quarantined` (macOS) | `xattr -dr com.apple.quarantine third_party/llvm-mingw-*` |

Full list: [troubleshooting.md](https://github.com/apexJCL/xboxrecomp-cli/blob/main/docs/troubleshooting.md).

## Questions about xbr

Open an issue on [xboxrecomp-cli](https://github.com/apexJCL/xboxrecomp-cli/issues), not on xboxrecomp.
