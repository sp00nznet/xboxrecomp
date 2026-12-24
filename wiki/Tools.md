# Tools

> **Level:** Beginner · **Use:** reference · New words? See the [[Glossary]].

**All tools are Python. Run them from the xboxrecomp folder** as `py -3 -m tools.<name>`. Not from your game folder; pass your game's files as paths. Full usage: [tools/README.md](https://github.com/sp00nznet/xboxrecomp/blob/main/tools/README.md).

## The pipeline (in order)

| # | Tool | Does | Output |
|---|---|---|---|
| 1 | `xbe_parser` | Reads XBE headers, sections, kernel imports | `*_analysis.json` |
| 2 | `disasm` | Finds every function | `functions.json`, `xrefs.json` |
| 3 | `func_id` | Labels CRT, XDK, RenderWare code | classified functions |
| 4 | `abi_analysis` | Recovers calling conventions | `abi_functions.json` |
| 5 | `recomp` | Lifts x86 to C | `recomp_*.c`, dispatch, headers |

## Helpers

| Tool | Does |
|---|---|
| `new_game` | `--toml` writes a `game.toml` (copies the template first if the folder is new). Prefer `xbr new`, see [[xboxrecomp CLI]] |
| `doctor.py` | Bring-up health report |
| `stackwalk.py`, `symbolize.py` | Crash backtraces |
| `seed_from_log` | Adds functions seen at runtime but missed by disasm. Needs a **UTF-8** log; try `--dry-run` first. See [ICALL fix loop](Debugging#the-icall-fix-loop) |
| `rtti` | Class names and vtables from MSVC RTTI ([doc](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/technical/rtti-recovery.md)) |
| `ghidra_naming`, `ida_naming` | Optional real function names ([Ghidra](https://github.com/sp00nznet/xboxrecomp/blob/main/tools/ghidra_naming/README.md), [IDA](https://github.com/sp00nznet/xboxrecomp/blob/main/tools/ida_naming/README.md)) |
| `debug_symbols` | Source file names from debug-build asserts ([doc](https://github.com/sp00nznet/xboxrecomp/blob/main/tools/debug_symbols/README.md)) |
| `split` | One `.s` file per function, for decomp ([doc](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/DECOMP.md)) |
| `xiso` | Xbox disc image handling |
| `xmv` | Xbox movie (XMV) demuxer |
| `kernel_audit`, `validate_ordinals.py` | Checks kernel coverage and ordinals |
| `conformance` | Tests lifted C against the real CPU ([doc](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/technical/conformance-testing.md)) |
| `sdk_validate.py` | Scores the toolkit on XDK sample XBEs (no game needed) |

## Tests

```
py -3 -m pytest tools/       # fast unit tests, no game needed
py -3 -m tools.conformance   # lifted C vs the real CPU
```
