# FAQ

> **Level:** Everyone · **Read:** 6 min

Each answer starts with the short answer. Read more only if you need it.

**Jump to:** [The basics](#the-basics) · [Before you start](#before-you-start) · [Your computer](#your-computer) · [While you work](#while-you-work) · [Playing your port](#playing-your-port) · [Sharing and the law](#sharing-and-the-law) · [Getting help](#getting-help)

---

## The basics

### What does xboxrecomp do?

**It turns an original Xbox game into a normal PC program.**

- It reads the game's code.
- It writes that code out as C.
- You build the C into a program that runs on your PC.

More: [[How It Works]].

### Is it an emulator?

**No.**

- An emulator runs the game's code live, while you play.
- xboxrecomp translates the code once, before you play.
- The result is a normal program. No emulator runs.

### Does it work on Xbox 360 games?

**No.** Only the original Xbox (2001–2005).

For Xbox 360 games, use [XenonRecomp](https://github.com/hedge-dev/XenonRecomp).

### Is it a finished port of my game?

**No.** It is a toolkit, not a button.

- You get the game's code as C.
- The first run crashes. That is normal.
- You fix it one crash at a time until the game runs.

See what "done" looks like: [[Is This For Me]].

### Has anyone ported a game already?

**Yes, many.**

See the list: [Projects Using This Toolkit](https://github.com/sp00nznet/xboxrecomp/blob/main/README.md#projects-using-this-toolkit).

---

## Before you start

### What do I need to know?

**A terminal, basic C and basic Git.**

- You do **not** need to know x86 assembly to start. You pick it up as you go.
- Reverse engineering skills help, but are not required.

Full list: [[Is This For Me]].

### Can I try it without a game?

**Yes.**

[[Your First Run]] uses a tiny test file that comes with xboxrecomp. It takes about 10 minutes.

### Which game should I try first?

**Pick something small, offline and simple.**

Good signs:
- It does not need Xbox Live.
- It uses one main thread, not many.
- It has a small amount of code.
- It uses the RenderWare engine.

More: [[Choosing a Game]].

### How do I get the game's files?

**Dump a disc you own, then extract it.**

- Copy your disc to an image file.
- Extract it with `extract-xiso` or `xdvdfs`.
- Inside you find `default.xbe`. That is the game's program.

Step by step: [[Getting Started]].

### How long does a game take?

**It depends on the game.**

- A first build: a few evenings.
- A full port: weeks to months.
- Example: Burnout 3 took about two weeks to draw its 3D tracks.
- With the first-boot tools, 10 of 17 test games reached a title screen from a fresh build. See [[What 17 Games Taught Us]].

---

## Your computer

### Which operating system can I use?

**Windows, Linux or macOS.**

| System | Graphics |
|---|---|
| Windows 10 or 11 | Direct3D 11 |
| Linux | OpenGL, with SDL2 |
| macOS | OpenGL, with SDL2 |

Both x86-64 and arm64 computers work. Windows is the easiest place to start.

### How much disk space do I need?

**About 20 GB for one game.**

### Do I need Visual Studio?

**On Windows, for the normal route, yes.**

- Visual Studio 2022 gives you the MSVC compiler.
- Other route: [[xboxrecomp CLI]] can build the Windows `.exe` with llvm-mingw instead. That works from Windows, Linux or macOS.

Install guide: [[Set Up Your PC]].

### Do I need IDA or Ghidra?

**No.**

- You only need Python and Capstone.
- Ghidra or IDA are optional. They give functions nicer names.

---

## While you work

### My game crashes on the first run. Is something broken?

**No. That is expected.**

Every crash tells you the next thing to fix.

- Look up your error: [[Common Issues]].
- Find out why it crashes: [[Debugging]].

### Where do I put my game's files?

**In your own repo. Never inside xboxrecomp.**

- Each game is its own project, made from the `templates/new-game` template.
- xboxrecomp stays the same for every game.

How: [[Game Repo Workflow]].

### How do I make a `game.toml`?

**Use xboxrecomp-cli and run `xbr new`.**

Get it here: [xboxrecomp-cli](https://github.com/apexJCL/xboxrecomp-cli). Guide: [[xboxrecomp CLI]].

### What are the `RECOMP_*` settings?

**Switches you set before you run the game.**

- Almost all are off by default.
- Turn one on only when your game needs it.

Cheat sheet: [[Environment Variables]].

### Can I change the game's code?

**Yes. The C code is yours to change.**

Fixes, speed-ups and mods like widescreen or HD all come after the game is playable. See [[Road to the Title Screen]].

---

## Playing your port

### Can I use a controller?

**Yes.**

- A gamepad works. Windows uses XInput. Linux and macOS use SDL.
- No controller? Set `RECOMP_KEYBOARD=1` to use the keyboard as player 1.

### Where do my saves go?

**In the game folder, unless you choose another place.**

To keep saves somewhere else, set `RECOMP_SAVE_DIR` to a full folder path. The folder is made for you if it is missing.

### Does online play work?

**No.** Xbox Live does not exist any more.

Games that need Xbox Live to start are hard. Pick an offline game first.

### Does it run on Steam Deck?

**Yes.** Several ports run there through Proton.

See the platform column in [Projects Using This Toolkit](https://github.com/sp00nznet/xboxrecomp/blob/main/README.md#projects-using-this-toolkit).

---

## Sharing and the law

### Is this legal?

**The tools are. Game files are not yours to share.**

- xboxrecomp contains tools and docs only. No game code.
- You must own every game you recompile.
- Never share game code, XBEs, disc images or game assets.

### Can I share my finished port?

**Share your code. Never share game files.**

- Your game repo, with your fixes, is fine to share.
- Players supply their own copy of the game.
- xboxrecomp-cli has a player wizard built for this.

### What licence is xboxrecomp under?

**MIT, with two exceptions.**

- The audio code in `src/apu/` comes from xemu. It is LGPL-2.1 or later.
- `src/nv2a/nv2a_regs.h` is also LGPL-2.1 or later.
- Linking these from your game is fine.

Details: [NOTICE](https://github.com/sp00nznet/xboxrecomp/blob/main/NOTICE).

---

## Getting help

### Where do I ask for help?

**On the [sp00nznet recomp Discord](https://discord.gg/CRpzGWZFcu).**

Use the copy-paste template on [[Asking for Help]]. Good questions get fast answers.

### I don't understand a word. Where do I look?

**In the [[Glossary]].**

Every term is there in one table.

### I found a mistake in this wiki. What do I do?

**Tell us on Discord, or open an issue.**

Want to fix it yourself? See [[Contributing]].
