"""Generate real lifter output for the runtime regression; run by CMake."""
from pathlib import Path
import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from tools.recomp.disasm import Instruction, Operand
from tools.recomp.lifter import Lifter

out = ['#include "recomp_types.h"', '#define esp g_esp']
for mnemonic in ('cli', 'sti', 'sgdt', 'ljmp', 'pushfd', 'popfd'):
    operands = [Operand(type='mem', mem_base='esp', mem_disp=6)] if mnemonic == 'sgdt' else []
    text = '[esp + 6]' if mnemonic == 'sgdt' else '8:0x10007' if mnemonic == 'ljmp' else ''
    insn = Instruction(0x10000, 7 if mnemonic == 'ljmp' else 1, mnemonic, text, '', operands=operands)
    body = '\n'.join(Lifter().lift_instruction(insn))
    out.append(f'void probe_{mnemonic}(void) {{\n{body}\n}}')
Path(sys.argv[1]).write_text('\n'.join(out) + '\n')

from tools.conformance.mkxbe import build
Path(sys.argv[2]).write_bytes(build())
