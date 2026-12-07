# PR #398: Burnout Revenge run on upstream main

**Smoke test only. This does not satisfy the functional title-regression
requirement. PR #398 remains in draft; see [the subsequent investigation](pr398-title-investigation.md).**

Tested on 7 December 2026 (Australia/Brisbane). This is a real title boot,
not the synthetic XBE regression. It demonstrates live IF/mask changes and
continued title execution; it does not establish a gameplay improvement.

## Inputs and build

- Upstream main: `e71693bb389e604cefd2f39dc35cc18b1a8ff5c2` (v0.19.0).
- Runtime and translator: main plus PR #398 commit
  `5cad446c134a4cfc898249a4c46f27fcb8edc803`.
- Title: **Burnout Revenge**, retail title ID `45410076`, XDK 5849.
- `default.xbe` SHA-256:
  `89a05bcb93f564d39631438f64f90aa3c34ea4f4ac96ee4b04ba5cf72d7ce258`.
- Host: macOS 27.2.1, arm64, Apple Clang 21.0.0, Python 3.10.19.
- Native build: `RelWithDebInfo`, `-O1 -g -DNDEBUG`, six build jobs.

The title was extracted from the player's local image with main's
`tools.xiso`. Main's parser, disassembler, function identification, ABI
analysis and translator regenerated all guest code: 24,599 functions,
zero translation failures and zero unresolved stubs. Disassembly selected
`.text` plus `XMV,DSOUND,WMADEC,XONLINE,XNET,D3D,XGRPH,XPP,DOLBY`; translation
used `--all --split 300`. No guest functions were manually replaced.

The POSIX host launcher came from the Burnout 3 project at
`bba169dc75994a030d936086dd9323f8e36357b9`. Its title name, entry-point log,
and game directory were adapted for Revenge. The fork-only auto-profile
hook was disabled and missing upstream TLS register declarations were
added. The existing runtime's host fence and frame-counter registrations
used Revenge's device pointer `0x003A07C8`, fence offsets `0x2C/0x30`, and
frame-counter offset `0x1DE8`. These were checked against Revenge's generated
D3D code, rather than retaining Burnout 3's device address. No runtime from
the local portability fork was linked.

Read-only diagnostic counters and bounded log samples were added to the
scratch runtime's CLI/STI/SGDT helpers and the launcher's unimplemented hook.
The same instrumented executable was used for both switch positions. These
probes are measurement instrumentation, not part of the shipped change.

## Comparison

Both arms used fresh, separate HDD directories and the same extracted game
files. The common configuration was:

```sh
RECOMP_GAME_FILES=/path/to/extracted/revenge
RECOMP_HDD_DIR=/path/to/this/arm/hdd
RECOMP_DISPATCH_GATE=1
RECOMP_IRQ_SAFE_POINTS=1
RECOMP_IRQ_SAFE_FORCE=0
RECOMP_DPC_ON_RAISE=0
RECOMP_PB_EXEC=1
SDL_AUDIODRIVER=dummy
```

The off arm set `RECOMP_PRIVILEGED_INSTRUCTIONS=0`; the on arm set it to `1`.
Holding the gate settings equal isolates the instruction implementation
from the option's automatic gate enablement. The executable ran headless
with its normal title entry point, first for 45 seconds without input, then
for 60 seconds with the same timed pad script in each arm. The scripted
pair ran in reverse order (on, then off).

The script supplied Start every three seconds from 3 through 30 seconds,
then A every three seconds from 35 through 59 seconds. These are supplied
input events, not a claim that the title reached a particular menu or race.
All four runs reached the title's graphics/sound assets and intro/attract
movie reads (`EA_E_N.xmv`, `CRRW_N.xmv`, `ATTR_N.xmv`) and ended at the requested
time with exit status zero. No fault report was recorded.

## Observed instruction behavior

The default hook was reached at XPP `cli` VA `0x003A8902` and `sti` VA
`0x003A8913`, running at IRQL 2:

```text
[PR398-HOOK] cli VA=003A8902 irql=2 IF=1 count=1
[PR398-HOOK] sti VA=003A8913 irql=2 IF=1 count=1
```

With the option enabled, representative samples from that live title path
showed:

```text
[PR398-CLI] enabled before irql=2 IF=1 count=1
[PR398-CLI] enabled after irql=2 IF=0 count=2
[PR398-STI] enabled before irql=2 IF=0 count=2
[PR398-CLI] enabled before irql=2 IF=1 count=1
```

Thus the new implementation does not take the old implementation's
"already masking" exit at DISPATCH_LEVEL: IF actually clears, an independent
IF mask is owned, and subsequent CLI samples confirm the previous STI
released it while retaining the IRQL mask. This is the measured behavior
change on current main. The default hook remains available when disabled.

The enabled 45-second run recorded 97 CLI helper entries, 121 STI helper
entries, zero SGDT entries and a final global raised count of zero. The
60-second run recorded 97 CLI entries, 154 STI entries, zero SGDT entries,
and again a final raised count of zero. STI totals include IF restoration
and thread/context cleanup; they are not counts of guest STI opcodes and
should not be compared one-for-one with CLI to infer balance.

## Limits

The observed XPP calls were at IRQL 2. These runs do not show a title-level
failure being repaired, an interrupt racing the original XPP reads, a frame
rate improvement, or a completed race. Device clock/register updates remain
independent of interrupt delivery. The result must not be described as
making the USB/APU reads atomic.

SGDT was not reached, and this is not runtime title evidence for the GDT
patch/CS-reload path. Nor is it a natural title reproduction of
`pushfd; cli; ...; popfd` releasing an active mask. Those cases remain
covered by `tests/privileged_instructions`, including its generated-code,
posted-IRQ, POPFD, IRQL, thread-exit and guest-layout lifetime checks.

The first exploratory pair omitted Revenge's fence registrations. Both
waited in graphics initialization without reaching the privileged sites;
those runs were excluded from the successful comparison above.
