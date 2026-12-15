"""Read a runtime log whatever saved it.

Windows PowerShell 5.1 (the "Developer PowerShell for VS" too) saves
`game.exe 2> stderr.txt` as UTF-16. Read as UTF-8 every other byte is a NUL,
no pattern matches, and seed_from_log / doctor quietly found nothing.
"""

from __future__ import annotations

import codecs


def read_log(path):
    """Text of a log file: UTF-8 (with or without BOM) or UTF-16."""
    with open(path, "rb") as fh:
        data = fh.read()
    if data.startswith((codecs.BOM_UTF16_LE, codecs.BOM_UTF16_BE)):
        return data.decode("utf-16", errors="replace")
    if data.startswith(codecs.BOM_UTF8):
        return data[3:].decode("utf-8", errors="replace")
    sample = data[:4096]
    # ponytail: ASCII-heavy UTF-16LE without a BOM; NULs at odd offsets.
    if len(sample) >= 8 and sample[1::2].count(0) > len(sample) // 4:
        return data.decode("utf-16-le", errors="replace")
    return data.decode("utf-8", errors="replace")
