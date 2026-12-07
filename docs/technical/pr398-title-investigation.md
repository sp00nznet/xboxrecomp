# PR #398: search for a functional title reproducer

Status on 7 December 2026: **no qualifying title failure found; keep #398 in draft**.
The earlier Revenge run established live IF/mask changes, not a title issue
fixed by those changes. It is smoke coverage and does not close this blocker.

## Scope and method

Audited the seven Xbox images available locally: Burnout 2, Burnout Revenge,
FlatOut, FlatOut 2, NFS Hot Pursuit 2, NFS Underground, and NFS Underground 2.

The analysis used upstream main `e71693bb` (v0.19.0), its XBE parser,
disassembler and `FunctionTranslator.decode_function` reachability pass.
The audit helper reports retained `cli`, `sti`, `sgdt`, `ljmp` and `popfd`
sites with detected owners and short contexts. This removes simple dead
bytes and operand-byte matches, but is **not** global/runtime reachability
proof. Detector mistakes can still supply false function boundaries.

For each image, disassembly covered `.text` and its applicable code-library
sections from `XACTENG,D3D,D3DX,XGRPH,DSOUND,WMADECXM,WMADEC,XONLINE,XNET,XPP,XMV,DOLBY`.
Data, language and image sections were not added as code. The audit inspected
all functions in the resulting database, using a conservative byte filter
before detailed per-function recovery. No guest code or kernel identity was
modified to force a candidate path to execute.

The only runtime experiment cited here remains the earlier Revenge boot
comparison. **The other six titles were statically audited, not claimed to
have passed boot/gameplay tests.**

## Findings after manual triage

A region below means one CLI/STI pair, not two independent failure cases.

| Title | XPP sampling CLI | Other meaningful CLI regions | SGDT site | POPFD contexts |
|---|---|---|---|---|
| Burnout 2 | `002928E2` | old-kernel patch; GDT swap | `000E6D14` | XNET saved-flags wrapper |
| Burnout Revenge | `003A8902` | old-kernel patch; GDT swap | `001E13EC` | CPUID probe; XNET saved-flags wrapper |
| FlatOut | `0026FCF5` | old-kernel patch; GDT swap | `000D2D1C` | two CPUID probes; XNET saved-flags wrapper |
| FlatOut 2 | `002DB1B5` | old-kernel patch; GDT swap | `00135B4C` | two CPUID probes; XNET saved-flags wrapper |
| NFS Hot Pursuit 2 | `001AE02D` | none found | none found | two WMA CPU-feature probes |
| NFS Underground | `001F235D` | old-kernel patch; GDT swap | `00169414` | codec callback saved-flags wrapper |
| NFS Underground 2 | `0033D16D` | old-kernel patch; GDT swap | `00220364` | CPUID probe; codec callback and XNET saved-flags wrappers |

### Old-kernel patch

All six instances check the same kernel builds: 3944, 4034, 4039 and
4816–4818, plus the expected original kernel bytes, before the CLI-protected
write. Main reports build 5849 (`src/kernel/kernel_xbox.c`), which takes the
skip path. This is not a stock-main failure repaired by lifting CLI/STI.
Changing the reported build just to enter the patch would manufacture a test
condition rather than supply the requested title reproducer.

### GDT/INIT patch

The six SGDT helpers are the same descriptor-exchange sequence with a
selector-8 far jump to its next instruction. Their installation paths inspect
the kernel PE header for `INIT`; restoration paths depend on the descriptors
saved during installation. Main intentionally maps a zero-filled fake kernel
header, setting only `e_lfanew`, so `NumberOfSections` remains zero
(`src/kernel/xbox_memory_layout.c`). The inspected install paths skip the
swap. No normal-main case reaching the helper was established.

### XPP sampling

All seven XPP pairs contain the same straight-line read sequence between CLI
and STI: the HCCA frame number and APU timer register. The body has no call
or flag restore between the pair. The earlier Revenge run observed it in a
DPC at IRQL 2. No observed title failure is repaired by IF/mask bookkeeping
there. Masking IRQ delivery does not stop the device threads updating those
registers, so these reads must not be described as an atomic sample.

Any benefit that also occurs with main's existing dispatch gate enabled is
not evidence for the new privileged-instruction semantics. A future comparison
must control that gate separately.

### POPFD

The CPU-feature probes toggle EFLAGS.ID, not IF. The other retained restores
save flags around callbacks. This audit found no custom CLI-to-POPFD critical
section: the meaningful CLI regions above already end with explicit STI.
The saved-flags wrappers are not evidence of the reviewed active-mask leak
without an actual execution that leaves IF disabled across the call and
needs POPFD to restore it. No such execution was reproduced here.

### False leads excluded

- Burnout 2 `0026436C`: an apparent CLI in a WMA floating-point coefficient
  table retained under an erroneous function range. Adjacent words form a
  smooth float sequence, not this instruction stream.
- Burnout 2 `0028C0B0`: an apparent far jump decoded from XPP structure data;
  it is also outside this PR's supported selector-8 fallthrough case.
- FlatOut 2 `0002C10C`: the CLI byte is inside a jump-table entry naming
  `0002C0FA`; the reported gap-prologue function starts in the table.
- NFS Underground `000D9D91`, `000D9D9D`, `000D9DA9`: apparent POPFD sites in
  another pointer table, not a flags-restoration routine.

These are candidate-discovery limitations, not new bugs fixed by #398.

## Repeating the search

Use the same image for both commands; keep generated analysis outside source:

```sh
python -m tools.disasm /path/default.xbe --text-only \
  --extra-sections XACTENG,D3D,D3DX,XGRPH,DSOUND,WMADECXM,WMADEC,XONLINE,XNET,XPP,XMV,DOLBY \
  -o /path/to/scratch/disasm
python -m tools.recomp.audit_privileged /path/default.xbe \
  /path/to/scratch/disasm/functions.json -o /path/to/scratch/privileged-audit.json
```

Review the candidate owners, real callers, version/header guards and saved
flags before selecting a runtime test. Five focused tests cover dead bytes,
opcode-like immediates, alias owners, descriptor instructions and a flag
restore without CLI.

## Readiness criterion

Keep the PR in draft until there is an unmodified title and repeatable input
that fail on main with the feature off, and the same failure is corrected
with it on. Match saves and other switches, control the existing gate
separately, and verify the affected instruction path ran. A crash trap
configured specifically to stop on an untranslated instruction, a forced
kernel-version/header change, a synthetic fixture, or changed diagnostic
counters is not sufficient before-and-after evidence.

The seven-image audit supplies leads and exclusions, not that evidence.
A different affected title/path or a concrete failure report is still needed.
