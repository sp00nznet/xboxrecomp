"""tests for tools/logtext.py: logs saved as UTF-16 by PowerShell 5.1."""

from __future__ import annotations

import codecs

import pytest

from tools import doctor
from tools.logtext import read_log
from tools.seed_from_log.__main__ import scan_log

LOG = "game.exe : [ICALL] Failed to resolve VA 0x0012ABCD\r\nsecond line é\r\n"


@pytest.mark.parametrize("data", [
    LOG.encode("utf-8"),
    codecs.BOM_UTF8 + LOG.encode("utf-8"),
    codecs.BOM_UTF16_LE + LOG.encode("utf-16-le"),
    codecs.BOM_UTF16_BE + LOG.encode("utf-16-be"),
    LOG.encode("utf-16-le"),   # no BOM
])
def test_every_encoding_reads_the_same(tmp_path, data):
    path = tmp_path / "stderr.txt"
    path.write_bytes(data)
    assert read_log(path) == LOG
    assert 0x0012ABCD in scan_log(read_log(path))
    report = doctor.parse_runtime_log(str(path))
    assert report["unresolved_icall"] == {"0x0012ABCD": 1}
