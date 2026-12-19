"""Find the XDK D3D device pointer, for RECOMP_D3D_DEVICE.

A title on the stock D3D library waits for the GPU by comparing its write
sequence at device+0x2C with the word device+0x30 points to, which only the
GPU moves. In a recompile nothing moves it, so the title sits at its first
fence or ring-space check: alive, files open, no frames. RECOMP_D3D_DEVICE
names the guest global that holds the device pointer, and the runtime then
answers the wait (see docs/technical/d3d8ltcg-device-context.md).

This reads the XBE's code for that wait -- a global loaded into a register,
[reg+0x30] loaded and dereferenced, [reg+0x2C] used nearby -- and prints the
global the most such waits go through:

    py -3 -m tools.d3d_wait game/default.xbe

Some titles link a D3D build whose device fields sit four bytes later: the
write sequence at +0x30 and the GPU word's pointer at +0x34. When no wait reads
the stock offsets, the shifted ones are tried, and the switch takes the
offset form (RECOMP_D3D_DEVICE=<va>:0x30:0x34).

A title can have more than one global that waits like this (a wrapper of
its own around D3D, say), and the busiest one need not be the device: on one
title the global with eight such waits was not it and the one with a single
wait was. So a global the code also loads where it writes the GPU's
semaphore-release command -- the pushbuffer header 0x00041D70, which is how
D3D asks the GPU to move that word -- ranks first.

Nothing here names a game.
"""

from __future__ import annotations

import argparse
import sys
from collections import Counter

from capstone import CS_ARCH_X86, CS_MODE_32, CS_OP_IMM, CS_OP_MEM, CS_OP_REG, Cs

DATA_SECTIONS = {".data", ".data1", ".rdata", ".idata", ".edata", ".reloc", ".tls"}
WINDOW = 16   # instructions between the loads that still count as one wait
RELEASE_WINDOW = 64   # instructions from a global's load to the release header
# Pushbuffer header: one parameter, subchannel 0, method 0x1D70
# (BACK_END_WRITE_SEMAPHORE_RELEASE) -- the command that moves the GPU word.
SEMAPHORE_RELEASE = 0x00041D70


# (write sequence, GPU word pointer) offsets in the device: stock XDK D3D first.
OFFSETS = ((0x2C, 0x30), (0x30, 0x34))


def find(code, is_global, put=0x2C, get=0x30):
    """code: [(va, bytes)] of executable sections. is_global(va) -> bool.

    Returns [(global_va, waits)] for globals that are also read at +put (the
    write sequence) somewhere: those loaded near a semaphore-release command
    first, then by most waits.
    """
    cs = Cs(CS_ARCH_X86, CS_MODE_32)
    cs.detail = True
    cs.skipdata = True
    waits, seq, release = Counter(), set(), set()
    for base, data in code:
        dev, sem = {}, {}   # reg -> (global, insn index)
        loads = {}          # global -> insn index of its latest load
        for i, insn in enumerate(cs.disasm(data, base)):
            if insn.id == 0:          # skipped data
                dev.clear(); sem.clear(); loads.clear()
                continue
            if any(op.type == CS_OP_IMM and op.imm & 0xFFFFFFFF == SEMAPHORE_RELEASE
                   for op in insn.operands):
                release.update(g for g, at in loads.items() if i - at <= RELEASE_WINDOW)
            new_dev = new_sem = None
            for op in insn.operands:
                if op.type != CS_OP_MEM:
                    continue
                m = op.mem
                got = dev.get(m.base)
                if got and i - got[1] <= WINDOW and not m.index:
                    if m.disp == put:
                        seq.add(got[0])
                    elif m.disp == get and insn.mnemonic == "mov":
                        new_sem = got[0]
                got = sem.get(m.base)
                if got and i - got[1] <= WINDOW and m.disp == 0 and not m.index:
                    waits[got[0]] += 1
                    del sem[m.base]
                if (insn.mnemonic == "mov" and not m.base and not m.index
                        and m.segment == 0 and is_global(m.disp & 0xFFFFFFFF)):
                    new_dev = m.disp & 0xFFFFFFFF
                    loads[new_dev] = i
            for r in insn.regs_access()[1]:
                dev.pop(r, None); sem.pop(r, None)
            if (new_dev is not None or new_sem is not None) and insn.operands:
                dst = insn.operands[0]
                if dst.type == CS_OP_REG:
                    if new_dev is not None:
                        dev[dst.reg] = (new_dev, i)
                    else:
                        sem[dst.reg] = (new_sem, i)
    found = [(g, n) for g, n in waits.most_common() if g in seq]
    return sorted(found, key=lambda gn: gn[0] not in release)   # stable: waits order kept


def find_in_xbe(path):
    """[(global_va, waits)] at the stock offsets (see find_offsets_in_xbe)."""
    found, offs = find_offsets_in_xbe(path)
    return found if offs == OFFSETS[0] else []


def switch_value(g, offs):
    """RECOMP_D3D_DEVICE's value: the plain form for stock offsets."""
    if offs == OFFSETS[0]:
        return "0x%08X" % g
    return "0x%08X:0x%X:0x%X" % (g, offs[0], offs[1])


def find_offsets_in_xbe(path):
    """([(global_va, waits)], (put, get)) for the first offset pair any wait
    reads, or ([], None)."""
    from tools.xbe_parser.xbe_parser import SECTION_EXECUTABLE, XBEParser
    xbe = XBEParser(path).parse()
    code = [(s.virtual_addr, xbe.raw_data[s.raw_addr:s.raw_addr + s.raw_size])
            for s in xbe.sections
            if s.flags & SECTION_EXECUTABLE and s.raw_size and s.name not in DATA_SECTIONS]
    spans = [(s.virtual_addr, s.virtual_addr + s.virtual_size) for s in xbe.sections]
    is_global = lambda va: any(lo <= va < hi for lo, hi in spans)
    for put, get in OFFSETS:
        found = find(code, is_global, put, get)
        if found:
            return found, (put, get)
    return [], None


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("xbe", help="the title's default.xbe")
    args = ap.parse_args(argv)
    found, offs = find_offsets_in_xbe(args.xbe)
    if not found:
        print("No XDK D3D GPU wait found: the title may not use the stock D3D"
              " library. RECOMP_D3D_DEVICE does not apply.")
        return 1
    for g, n in found[:3]:
        print("0x%08X  %d wait(s) read GPU progress through it" % (g, n))
    print("\nSet for this title (with RECOMP_PB_EXEC=1 the pushbuffer executor"
          " answers the wait; without it the GPU reads as always caught up):")
    if offs != OFFSETS[0]:
        print("(device fields at +0x%X/+0x%X, not the stock +0x2C/+0x30)" % offs)
    print("RECOMP_D3D_DEVICE=" + switch_value(found[0][0], offs))
    return 0


if __name__ == "__main__":
    sys.exit(main())
