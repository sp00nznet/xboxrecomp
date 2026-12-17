# xboxrecomp Wiki

**xboxrecomp turns an original Xbox game (`default.xbe`) into a native program** for Windows, Linux or macOS. No emulator. The game's x86 code is translated to C, then compiled.

- Community: [sp00nznet recomp Discord](https://discord.gg/CRpzGWZFcu)
- Source: [sp00nznet/xboxrecomp](https://github.com/sp00nznet/xboxrecomp) · Version: see the [Changelog](https://github.com/sp00nznet/xboxrecomp/blob/main/README.md#changelog)

> [!TIP]
> **Brand new? Your first hour:**
> 1. [[Is This For Me]] (3 min): what you need to know, what "done" looks like
> 2. [[Set Up Your PC]] (20–40 min): install the tools, then [[Check Your PC]] (1 min)
> 3. [[Your First Run]] (10 min): run the whole pipeline on a test file, **no game needed**
>
> After that you're ready for a real game.

## Which page do I need?

| I want to… | Go to |
|---|---|
| Know if I can do this | [[Is This For Me]] |
| Install the tools | [[Set Up Your PC]] |
| Check my PC has everything | [[Check Your PC]] |
| Try it without a game | [[Your First Run]] |
| Pick a game | [[Choosing a Game]] |
| Set up my game's repo | [[Game Repo Workflow]] |
| Recompile my game | [[Getting Started]] |
| Fix an error message | [[Common Issues]] |
| Find out why it crashes | [[Debugging]] |
| Understand a crash address | [[Crash Address Cheat Sheet]] |
| Get from booting to the menu | [[Road to the Title Screen]] |
| Learn from 17 real games | [[What 17 Games Taught Us]] |
| Ask someone | [[Asking for Help]] |
| Send a fix back | [[Contributing]] |

## All pages

**Start**
- [[Is This For Me]]: who it's for and what you'll need
- [[Set Up Your PC]]: install Python, Git, CMake, a compiler
- [[Check Your PC]]: one command checks it all, with a fix for each problem
- [[Your First Run]]: practice run, no game needed
- [[Game Repo Workflow]]: **where your game's files go (read before a real game)**
- [[Getting Started]]: from your XBE to a running `.exe`

**When things break**
- [[Common Issues]]: symptom → cause → fix, for every stage
- [[Debugging]]: tools and the fix loop
- [[Crash Address Cheat Sheet]]: read a crash report, look up the address
- [[Road to the Title Screen]]: the bring-up stages and how to know each is done
- [[What 17 Games Taught Us]]: results, switch recipes and lessons from 17 retail games
- [[Asking for Help]]: where to ask, plus a copy-paste template

**Learn more**
- [[How It Works]]: pipeline, runtime libraries, key ideas
- [[Choosing a Game]]: what makes a game easy or hard
- [[Environment Variables]]: the `RECOMP_*` switches you'll use most
- [[Tools]]: every pipeline tool
- [[xboxrecomp CLI]]: `xbr` and `game.toml`
- [[Glossary]]: every term in one table
- [[FAQ]]

**Help out**
- [[Contributing]]: how to send fixes back

## The golden rules

> [!IMPORTANT]
> - **Only use games you own.** Never share XBEs, ISOs or game assets.
> - **Your game lives in its own repo.** xboxrecomp stays game-agnostic. Each game is an opt-in project built from [`templates/new-game`](https://github.com/sp00nznet/xboxrecomp/tree/main/templates/new-game).
> - **Fixes that help every game go back to xboxrecomp** through a fork and a pull request. You choose every file you send.

## Where the full docs live

This wiki is a map. The detailed docs stay in the repo, so they don't go stale:

| Need | Doc |
|---|---|
| Every doc, plus a "by symptom" table | [docs/INDEX.md](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/INDEX.md) |
| Long walkthrough | [docs/GETTING_STARTED.md](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/GETTING_STARTED.md) |
| One guide per pipeline stage | [docs/pipeline/](https://github.com/sp00nznet/xboxrecomp/tree/main/docs/pipeline) |
| Deep dives (ICALLs, SEH, D3D, NV2A…) | [docs/technical/](https://github.com/sp00nznet/xboxrecomp/tree/main/docs/technical) |
| Xbox file formats | [docs/formats/](https://github.com/sp00nznet/xboxrecomp/tree/main/docs/formats) |
| All `RECOMP_*` switches | [environment-variables.md](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/runtime/environment-variables.md) |
| Using it as a decomp splitter | [docs/DECOMP.md](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/DECOMP.md) |
| Games already ported | [README: Projects Using This Toolkit](https://github.com/sp00nznet/xboxrecomp/blob/main/README.md#projects-using-this-toolkit) |
