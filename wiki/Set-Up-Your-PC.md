# Set Up Your PC

> **Level:** Beginner · **Time:** 20–40 minutes (mostly downloads)

**TL;DR:** Install Python, Capstone, CMake, Git and a C compiler. Then run [[Check Your PC]].

---

## Windows (recommended)

### Option A: one command per tool (winget)

Open **PowerShell** (Start menu → type "PowerShell"). Run these one at a time:

1. Python:
   ```
   winget install -e --id Python.Python.3.12
   ```
2. Git:
   ```
   winget install -e --id Git.Git
   ```
3. CMake:
   ```
   winget install -e --id Kitware.CMake
   ```
4. Visual Studio 2022 with the C++ tools (big download, about 10–20 minutes):
   ```
   winget install -e --id Microsoft.VisualStudio.2022.Community --override "--add Microsoft.VisualStudio.Workload.NativeDesktop --includeRecommended --passive"
   ```
5. **Close PowerShell and open a new one**, so the new tools are found.
6. Capstone (the disassembler library):
   ```
   py -3 -m pip install capstone
   ```
7. PowerShell 7, for running games and saving logs (the built-in PowerShell 5.1 saves logs the tools can't read):
   ```
   winget install -e --id Microsoft.PowerShell
   ```
   Open it by typing `pwsh`. See [which shell](Common-Issues#which-shell-should-i-use).

### Option B: installers by hand

1. **Python 3.10+** from [python.org](https://www.python.org/downloads/). On the first screen, **tick "Add python.exe to PATH"**.
2. **Git** from [git-scm.com](https://git-scm.com/download/win). Defaults are fine.
3. **CMake** from [cmake.org](https://cmake.org/download/). Choose "Add CMake to the system PATH".
4. **Visual Studio 2022 Community** from [visualstudio.microsoft.com](https://visualstudio.microsoft.com/vs/community/). In the installer, tick **"Desktop development with C++"**.
5. Open a **new** terminal and run `py -3 -m pip install capstone`.

---

## Linux

From the xboxrecomp folder (after cloning it, below):
```
bash tools/linux/install_deps.sh
python3 -m pip install capstone
```
Uses apt, pacman or dnf. Needs sudo.

## macOS

From the xboxrecomp folder:
```
bash tools/macos/setup.sh
```
This makes a Python venv and adds a `py` command, so the `py -3` commands in this wiki work as written.

---

## Get xboxrecomp

```
git clone https://github.com/sp00nznet/xboxrecomp.git
cd xboxrecomp
```

Planning to send fixes back? Clone **your fork** instead. See [[Game Repo Workflow]].

## Check that it all works

**Easiest:** from the xboxrecomp folder run

```
py -3 -m tools.setup_check
```

It prints PASS, WARN or FAIL for every tool above, with a fix under each problem. See [[Check Your PC]]. (`tools.setup_check` comes with [PR #428](https://github.com/sp00nznet/xboxrecomp/pull/428) (not merged yet).)

**By hand:** run each line. Each should print a version, not an error:

```
py -3 --version
git --version
cmake --version
py -3 -c "import capstone; print('capstone', capstone.__version__)"
```

On Linux/macOS, use `python3` in place of `py -3`.

Then run the fast test suite from the xboxrecomp folder (a few minutes):
```
py -3 -m pytest tools/ -q
```
You need `pip install pytest` first. A few **skipped** tests are normal. **Failed** tests are not: see [[Asking for Help]].

## Something went wrong?

| Problem | Fix |
|---|---|
| `py` not found | Use `python` (Microsoft Store Python) or reinstall from python.org with "Add to PATH" ticked |
| `cmake` not found | Open a **new** terminal. Still missing? Reinstall with the PATH option |
| `cl.exe` or MSVC not found at build time | Visual Studio is missing "Desktop development with C++". Open Visual Studio Installer → Modify → tick it |
| `No module named capstone` | `py -3 -m pip install capstone` |

More: [[Common Issues]].

**Next:** [[Your First Run]]
