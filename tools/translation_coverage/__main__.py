"""python -m tools.translation_coverage GAME_ROOT: see the package doc."""

import argparse
import json
import sys

from . import measure, residue_md, section_table, seeds_for, table


def main(argv=None):
    ap = argparse.ArgumentParser(prog="python -m tools.translation_coverage")
    ap.add_argument("root", help="the game's root (analysis/ and src/recomp/gen/ under it)")
    ap.add_argument("--gen", help="gen/ when it is elsewhere")
    ap.add_argument("--logs", action="append", default=[], help="run logs to scan for dispatch misses")
    ap.add_argument("--seeds", action="append", default=[], help="seed files (counts observed rows)")
    ap.add_argument("--ghidra-functions", help="a Ghidra export functions.json (gap evidence)")
    ap.add_argument("--ghidra-symbols", help="a Ghidra export symbols.json (residue evidence)")
    ap.add_argument("--library-symbols", action="append", default=[],
                    help="an imported symbol map of XDK library names (xdklib, xbsdb); bounds the library blocks")
    ap.add_argument("--residue-md", help="write the residue list (markdown) here")
    ap.add_argument("--json", help="write the measurement here")
    ap.add_argument("--seeds-out", help="write seed rows for the gaps classified as code here")
    ap.add_argument("--item", default="", help="a tracker ref for the seeds' source")
    a = ap.parse_args(argv)
    m = measure(a.root, a.gen, a.logs, a.ghidra_functions, a.seeds, a.ghidra_symbols,
                a.library_symbols)
    print(table(m))
    print()
    print(section_table(m))
    if a.json:
        with open(a.json, "w") as f:
            json.dump(m, f, indent=1)
    if a.residue_md:
        with open(a.residue_md, "w") as f:
            f.write(residue_md(m, a.root))
    if a.seeds_out:
        with open(a.seeds_out, "w") as f:
            json.dump(seeds_for(m["regions"], a.item), f, indent=2)
    return 0


if __name__ == "__main__":
    sys.exit(main())
