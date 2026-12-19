# Check Your PC

> **Level:** Beginner · **Time:** 1 minute · New words? See the [[Glossary]].

**TL;DR:** One command checks everything xboxrecomp needs. Fix every **FAIL** line, then run it again.

`tools.setup_check` comes with [PR #428](https://github.com/sp00nznet/xboxrecomp/pull/428) (not merged yet).

```
py -3 -m tools.setup_check
```

On Linux or macOS, use `python3` in place of `py -3`. Run it **from the xboxrecomp folder**.

It only **looks**. It never installs or changes anything.

---

## What you see

One line per item. Each line starts with a word:

| Word | Means | Do |
|---|---|---|
| **PASS** | Ready | Nothing |
| **WARN** | Optional, or will slow you down | Fix it when you can |
| **FAIL** | A step will break | **Fix it now.** Read the `Fix:` line under it |

Example (Windows, one problem):

```
xboxrecomp setup check
======================

[PASS] Operating system: Windows 10 AMD64
[PASS] Python: 3.12.4 at C:\Python312\python.exe
[PASS] Python launcher (py): found
[FAIL] Python package: capstone: not installed (needed to disassemble the XBE)
       Fix: Run: py -3 -m pip install capstone  (plain 'pip' can install into a different Python).
[PASS] Python package: pefile: 2024.8.26 (needed by tools.fusion and its tests)
[PASS] Python package: pytest: 8.3.2 (needed only to run the test suite)
[PASS] Git: git version 2.46.0.windows.1
[PASS] CMake: 3.30.2
[PASS] C compiler (Visual Studio): 17.11.35222.181 with C++ tools
[WARN] Compiler on PATH (for tests): none; the lifter tests will SKIP instead of run
       Fix: Open 'x64 Native Tools Command Prompt for VS 2022', or add LLVM: C:\Program Files\LLVM\bin to PATH.
[PASS] xboxrecomp checkout: D:\xboxrecomp (4f77b99 2026-12-16)
[WARN] Toolkit build folder: not configured yet (fine on a fresh clone)
       Fix: When you reach Getting Started step 6: cmake -S . -B build  then  cmake --build build --config Release
[PASS] Free disk space: 412 GB

Result: 10 pass, 2 warn, 1 fail
Fix every FAIL line above, open a new terminal, and run this again.
```

All PASS (WARN is OK)? The last line says **Ready**. Go to [[Your First Run]].

## What it checks

| Item | FAIL or WARN? | Usual fix |
|---|---|---|
| Python 3.10+ | FAIL | Install Python 3.12 from python.org |
| `py` launcher (Windows) | WARN | Reinstall Python with "py launcher" ticked, or type `python` |
| `capstone` | FAIL | `py -3 -m pip install capstone` |
| `pefile`, `pytest` | WARN | `py -3 -m pip install pefile pytest` (tests only) |
| Git | FAIL | Install from git-scm.com |
| CMake 3.20+ | FAIL | Install from cmake.org, tick "Add to PATH" |
| C compiler | FAIL | Windows: Visual Studio 2022 with **Desktop development with C++**. Linux: `bash tools/linux/install_deps.sh`. macOS: `xcode-select --install` |
| Compiler on PATH | WARN | Only for the tests. Without it, some tests **skip** |
| SDL2, libepoxy (Linux/macOS) | FAIL | Linux: `bash tools/linux/install_deps.sh`. macOS: `brew install sdl2 libepoxy pkg-config` |
| xboxrecomp checkout | FAIL | Clone it again |
| Toolkit build folder | WARN | Normal on a fresh clone |
| Free disk space (10 GB) | WARN | Free some space |
| Your XBE (only with `--xbe`) | FAIL | Check the path; it must be a real `default.xbe` |

After installing anything, **open a new terminal**. Old terminals don't see new tools.

## Options

| Add | Does |
|---|---|
| `--xbe "D:\Games\MyGame\default.xbe"` | Also checks your game file opens and is an XBE |
| `--log other.log` | Saves the report somewhere else |
| `--log ""` | Doesn't save a file |

The report is saved as **`setup_check.log`** in the folder you ran it from.

## Stuck?

Post `setup_check.log` with your question. See [[Asking for Help]].

**Next:** [[Your First Run]]
