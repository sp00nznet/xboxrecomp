"""A switch table outside the code section is still a jump table.

MSVC parks a switch's table in the code, next to its jump. Clang and GCC put
it in .rdata, where resync_jump_tables refused it because its slots do not
point into the table's own section. The function then ended at the dispatch
and every case became an indirect jump nothing resolved.
"""
import struct
from types import SimpleNamespace

from tools.disasm.engine import DisasmEngine
from tools.disasm.functions import FunctionDetector
from tools.disasm.labels import LabelManager
from tools.disasm.test_returning_body_switch import BASE, Image
from tools.disasm.xrefs import XRefTracker

RDATA = BASE + 0x100
ARMS = b"\x31\xc0\xc3" + b"\xb8\x01\x00\x00\x00\xc3" + b"\xb8\x02\x00\x00\x00\xc3"


class TwoSections(Image):
    def __init__(self, code, rdata):
        super().__init__(code.ljust(RDATA - BASE, b"\xcc") + rdata)
        self.section.virtual_size = RDATA - BASE
        self.sections.append(SimpleNamespace(
            name=".rdata", virtual_addr=RDATA, virtual_size=len(rdata),
            executable=True))

    def get_section_at_va(self, addr):
        for sec in self.sections:
            if sec.virtual_addr <= addr < sec.virtual_addr + sec.virtual_size:
                return sec
        return None

    def get_section_data(self, sec):
        off = sec.virtual_addr - BASE
        return self.data[off:off + sec.virtual_size]


def _switch(start, table):
    # jmp dword ptr [eax*4 + table], then its three arms
    first = start + 7
    return (b"\xff\x24\x85" + struct.pack("<I", table) + ARMS,
            struct.pack("<III", first, first + 3, first + 9))


def test_tables_in_rdata_are_measured_and_kept_apart():
    second = BASE + 0x40
    code1, table1 = _switch(BASE, RDATA)
    code2, table2 = _switch(second, RDATA + 12)
    # After the tables: a byte string that would decode as code.
    image = TwoSections(code1.ljust(0x40, b"\xcc") + code2,
                        table1 + table2 + b"\x55\x8b\xec\xc3")
    engine = DisasmEngine(image)
    engine.linear_sweep(image.section)
    engine.resync_jump_tables()

    assert engine.jump_tables == {RDATA: RDATA + 12, RDATA + 12: RDATA + 24}
    assert max(engine.instructions) < RDATA

    det = FunctionDetector(engine, image, XRefTracker(), LabelManager())
    det.detect_all([image.section])
    assert det.functions[BASE].end >= BASE + 7 + len(ARMS)
