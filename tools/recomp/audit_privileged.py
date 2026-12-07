"""Find privileged sites retained by main's per-function reachability pass.

Run after tools.disasm, using the same XBE and its functions.json:
    python -m tools.recomp.audit_privileged default.xbe disasm/functions.json -o audit.json

This is candidate discovery, not proof that a title reaches a site at runtime.
Output includes short instruction windows and direct caller addresses so a
reviewer can investigate guards without mistaking jump-table bytes for code.
"""
import argparse
import hashlib
import json
from pathlib import Path

from . import config
from .translator import FunctionTranslator
from tools.xbe_parser.xbe_parser import XBEParser

MNEMONICS = frozenset({'cli', 'sti', 'sgdt', 'ljmp', 'popfd'})


def number(value):
    return int(value, 0) if isinstance(value, str) else value


def retained_sites(translator, functions):
    """Report each retained VA once, with every detected owning function."""
    found = {}
    for start, info in sorted(functions.items()):
        end = number(info['end'])
        raw = translator._read_func_bytes(start, end)
        # Conservative byte prefilter: every supported instruction contains
        # one of these bytes; decoding still decides instruction boundaries.
        if not any(byte in raw for byte in (b'\xfa', b'\xfb', b'\xea', b'\x9d', b'\x0f\x01')):
            continue
        instructions, _ = translator.decode_function(start, end)
        for index, insn in enumerate(instructions):
            if insn.mnemonic not in MNEMONICS:
                continue
            site = found.setdefault(insn.address, {
                'address': f'0x{insn.address:08X}',
                'mnemonic': insn.mnemonic,
                'operands': insn.op_str,
                'section': info.get('section'),
                'owners': [],
                'context': [
                    {'address': f'0x{i.address:08X}', 'mnemonic': i.mnemonic,
                     'operands': i.op_str}
                    for i in instructions[max(0, index-5):index+8]
                ],
            })
            site['owners'].append({
                'start': f'0x{start:08X}',
                'called_by': info.get('called_by', []),
            })
    return [found[address] for address in sorted(found)]


def audit(xbe_path, functions_path):
    raw = Path(xbe_path).read_bytes()
    xbe = XBEParser(str(xbe_path)).parse()
    config.configure_from_xbe(str(xbe_path))
    functions = {}
    for entry in json.loads(Path(functions_path).read_text()):
        info = dict(entry)
        start = number(info['start'])
        info.update(_addr=start, end=number(info['end']))
        functions[start] = info
    translator = FunctionTranslator(raw, functions)
    return {
        'title': xbe.certificate.title_name,
        'title_id': f'{xbe.certificate.title_id:08X}',
        'xbe_sha256': hashlib.sha256(raw).hexdigest(),
        'function_count': len(functions),
        'scope': 'per-function reachable sites, not runtime reachability',
        'sites': retained_sites(translator, functions),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('xbe')
    parser.add_argument('functions')
    parser.add_argument('-o', '--output', required=True)
    args = parser.parse_args()
    result = audit(args.xbe, args.functions)
    Path(args.output).write_text(json.dumps(result, indent=2) + '\n')
    counts = {name: sum(s['mnemonic'] == name for s in result['sites'])
              for name in sorted(MNEMONICS)}
    print(result['title'], counts, flush=True)


if __name__ == '__main__':
    main()
