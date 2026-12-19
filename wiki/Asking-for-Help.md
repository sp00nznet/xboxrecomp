# Asking for Help

> **Level:** Everyone · **Time:** 5 minutes

**TL;DR:** Say which step, paste the exact error, and include the doctor report. Good questions get fast answers.

## Where to ask

| Question | Where |
|---|---|
| "How do I…?", "Is this normal?", "Anyone seen this?" | [sp00nznet recomp Discord](https://discord.gg/CRpzGWZFcu) |
| A bug in xboxrecomp (tool crash, wrong C, missing kernel call) | [GitHub Issues](https://github.com/sp00nznet/xboxrecomp/issues) |
| About `xbr` / `game.toml` | [xboxrecomp-cli Issues](https://github.com/apexJCL/xboxrecomp-cli/issues) |
| A bug in your own game's port | Your game repo first, then Discord |

## Before you ask (2 minutes)

1. Search [[Common Issues]] for your error text.
2. Search the Discord and [existing issues](https://github.com/sp00nznet/xboxrecomp/issues?q=is%3Aissue).
3. Make sure your xboxrecomp copy is up to date (`git pull`, or **Sync fork** + `git submodule update --remote xboxrecomp`).

## The template

Copy, fill in, paste:

```
**Game:** (name + region, e.g. "Marvel Nemesis, NTSC-U")
**xboxrecomp version:** (git log --oneline -1 inside xboxrecomp)
**OS:** (Windows 11 / Ubuntu 24.04 / macOS 15)
**Setup check:** (attach setup_check.log from: py -3 -m tools.setup_check, once PR #428 is merged)
**Stage:** (setup / parse / disasm / func_id / abi / recomp / build / first run / later)

**What I ran:**
<the exact command>

**What happened:**
<the exact error, copied as text, not a photo>

**What I expected:**
<one line>

**What I already tried:**
- 

**Doctor report:**
<output of: py -3 tools/doctor.py --runtime-log stderr.txt>

**RECOMP_* variables set:** (or "none")
```

## Tips for a good question

- **Paste text, not screenshots** of errors. Text can be searched.
- **Long logs:** attach a file, or paste the **first error** and the 20 lines before it.
- **Crash at runtime?** Include the whole `[CRASH]` block (it has the address), plus the last `[ICALL]` and `[KERNEL]` lines. Look the address up in the [[Crash Address Cheat Sheet]] first.
- **One problem per question.**
- **Say what changed** since it last worked.

## Never post

- Game files: XBEs, ISOs, assets, or big chunks of generated C from a game
- Tokens, passwords or keys
- Links to download games

## Found the fix yourself?

Post the answer where you asked. Even better: add it to the wiki's [[Common Issues]] page or open an issue. That's how this page grew.
