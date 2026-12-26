#!/usr/bin/env python3
"""Build a game's Ghidra naming project: the XBE analysed with the game's
own function starts seeded, Ghidra's names exported, then the game's symbol
maps imported on top, so the project, gen and the notes share one set of
names.

    python3 tools/ghidra_naming/naming_project.py --game-root <game> \\
        [--map config/symbols.toml --map config/names.toml] [--out DIR]

Everything goes under <game>/analysis/ghidra-naming/ (or --out): work/ (the
flat image), project/ (the Ghidra project, opened in the GUI as
project/<name>.gpr), export/ (Ghidra's functions.json and symbols.json,
before the maps: the FID library names). It is derived data, rebuilt from
the XBE, analysis/disasm/functions.json and the tracked maps at any time:
--reimport skips the analysis and only imports the maps again (after an edit
to a map). It is kept apart from the CLI's ghidra stage (analysis/ghidra/),
whose export feeds gen: this project changes nothing the pipeline reads.

Without --map, the maps are game.toml's [pipeline] symbols and names.

Ghidra 12 runs Python scripts through PyGhidra, which needs a Python with
the pyghidra package (the CLI's .venv-ghidra); --python names it, else
<game>/.venv-ghidra is used. GHIDRA_HOME, or Homebrew's ghidra, is the
install.
"""

import argparse
import os
import shutil
import subprocess
import sys
import tomllib

HERE = os.path.dirname(os.path.abspath(__file__))
SCRIPTS = os.path.join(HERE, "ghidra_scripts")


def ghidra_home():
    home = os.environ.get("GHIDRA_HOME")
    if home:
        return home
    brew = shutil.which("brew")
    if brew:
        r = subprocess.run([brew, "--prefix", "ghidra"], capture_output=True, text=True)
        p = os.path.join(r.stdout.strip(), "libexec")
        if r.returncode == 0 and os.path.isdir(p):
            return p
    sys.exit("no Ghidra: set GHIDRA_HOME")


def game_maps(root):
    with open(os.path.join(root, "game.toml"), "rb") as f:
        p = tomllib.load(f).get("pipeline", {})
    out = []
    for key in ("symbols", "names"):
        v = p.get(key)
        if v and os.path.join(root, v) not in out:
            out.append(os.path.join(root, v))
    return out


def game_name(root):
    with open(os.path.join(root, "game.toml"), "rb") as f:
        m = tomllib.load(f)
    return m.get("game", {}).get("slug") or os.path.basename(os.path.abspath(root))


def launcher(home, python):
    """The argv prefix that runs analyzeHeadless with PyGhidra."""
    return [
        python,
        os.path.join(home, "Ghidra", "Features", "PyGhidra", "support", "pyghidra_launcher.py"),
        home,
        "-H",
    ]


def jython_to_pyghidra(src, dst):
    """Ghidra 12 has no Jython: the same script under PyGhidra."""
    with open(src, encoding="utf-8") as f:
        text = f.read().replace("# @runtime Jython", "# @runtime PyGhidra")
    with open(dst, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--game-root", required=True)
    ap.add_argument("--map", action="append", default=[], help="a symbol map or names.toml (repeat)")
    ap.add_argument("--out", help="default: <game>/analysis/ghidra-naming")
    ap.add_argument("--python", help="a Python with pyghidra (default: <game>/.venv-ghidra)")
    ap.add_argument("--no-seed", action="store_true", help="let Ghidra find functions alone")
    ap.add_argument("--reimport", action="store_true", help="only import the maps again")
    ap.add_argument("--dry-run", action="store_true", help="print the commands, run nothing")
    a = ap.parse_args(argv)
    root = os.path.abspath(a.game_root)
    out = os.path.abspath(a.out or os.path.join(root, "analysis", "ghidra-naming"))
    maps = [os.path.abspath(m) for m in a.map] or game_maps(root)
    name = game_name(root)
    home = ghidra_home()
    python = a.python or os.path.join(root, ".venv-ghidra", "bin", "python")
    xbe = os.path.join(root, "game_files", "default.xbe")
    funcs = os.path.join(root, "analysis", "disasm", "functions.json")
    toolkit = os.path.dirname(os.path.dirname(HERE))
    work, proj, export, scripts = (os.path.join(out, d) for d in ("work", "project", "export", "scripts"))
    cmds = []
    if not a.reimport:
        cmds.append([sys.executable, os.path.join(HERE, "extract_for_ghidra.py"), xbe, "--out-dir", work])
        pre = [] if a.no_seed else ["-preScript", "SeedFunctions.py", funcs]
        cmds.append(
            launcher(home, python)
            + [proj, name, "-import", os.path.join(work, "xbe_flat.bin"), "-overwrite"]
            + ["-loader", "BinaryLoader", "-loader-baseAddr", "0x10000"]
            + ["-processor", "x86:LE:32:default", "-cspec", "windows"]
            + ["-scriptPath", scripts]
            + pre
            + ["-preScript", "SetAnalysisOptions.java"]
            + ["-postScript", "ExportXbeNames.py", export, "nodecompile"]
            + ["-postScript", "ImportSymbolMap.java"]
            + maps
        )
    else:
        cmds.append(
            launcher(home, python)
            + [proj, name, "-process", "xbe_flat.bin", "-noanalysis", "-scriptPath", scripts]
            + ["-postScript", "ImportSymbolMap.java"]
            + maps
        )
    for c in cmds:
        print("+ " + " ".join(c), flush=True)
    if a.dry_run:
        return 0
    for d in (work, proj, export, scripts):
        os.makedirs(d, exist_ok=True)
    shutil.copy2(os.path.join(SCRIPTS, "SetAnalysisOptions.java"), scripts)
    shutil.copy2(os.path.join(SCRIPTS, "ImportSymbolMap.java"), scripts)
    for py in ("SeedFunctions.py", "ExportXbeNames.py"):
        jython_to_pyghidra(os.path.join(SCRIPTS, py), os.path.join(scripts, py))
    env = dict(os.environ, PYTHONPATH=toolkit)
    for c in cmds:
        r = subprocess.run(c, env=env)
        if r.returncode:
            return r.returncode
    print("project: %s/%s.gpr" % (proj, name))
    return 0


if __name__ == "__main__":
    sys.exit(main())
