"""The analysis tools hold no title's addresses of their own.

A layout built in as a fallback still answers for every other title, and the
answers are wrong: code past the end of the table is "not code", and .text is
taken for somebody else's video library. The layout comes from the XBE or not
at all.
"""

import runpy
from pathlib import Path

ADDRESSES = ("_VA_START", "_VA_SIZE", "_VA_END", "_RAW_ADDR", "ENTRY_POINT",
             "KERNEL_THUNK_ADDR", "IMAGE_SIZE")


def test_settings_have_no_layout():
    for tool in ("disasm", "func_id", "recomp"):
        fresh = runpy.run_path(str(Path(__file__).parent / tool / "config.py"))
        found = {name: value for name, value in fresh.items()
                 if value and (name.endswith("SECTIONS") and isinstance(value, (list, dict))
                               or name.endswith(ADDRESSES))}
        assert not found, (tool, found)


if __name__ == "__main__":
    test_settings_have_no_layout()
    print("ok")
