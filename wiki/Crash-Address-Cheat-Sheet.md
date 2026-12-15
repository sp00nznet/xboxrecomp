# Crash Address Cheat Sheet

> **Level:** Intermediate · **Use:** look up a crash address · New words? See the [[Glossary]].

**Look up the `Xbox VA of fault` line, not `fault addr`.** Then find it in the tables below.

Part of [[Debugging]] (the fix loop, step 4). Checked against xboxrecomp v0.19.0.

---

## 1. Read the crash report

A crash prints a block like this to stderr:

```
[CRASH] Access violation at RIP=0x7FF6A1234567, fault addr=0xCDCDCDD5 (read)
  Xbox regs: eax=0x00000000 ecx=0xCDCDCDCD edx=0x00000001 esp=0x00F7FE40
  Xbox regs: ebx=0x00000000 esi=0xCDCDCDCD edi=0x00000000
  Xbox VA of fault: 0xCDCDCDD5
  in sub_0001A3F0+0x2C
  guest stack (return addresses, innermost first):
    [esp+0   ] 0x0001B2C4
```

| Line | What it tells you |
|---|---|
| `Xbox VA of fault` | **The address to look up.** The Xbox address the game tried to use |
| `fault addr` | The same address on your PC. Only differs when Xbox memory isn't at its usual place |
| `(read)` / `(write)` | Whether the game was reading or writing |
| `Xbox regs` | The game's registers. One that is equal or close to the fault address is usually the bad pointer |
| `in sub_XXXXXXXX+0x…` | The recompiled function that crashed. `XXXXXXXX` is its Xbox address. Needs the `.pdb` next to the `.exe` |
| `guest stack` | Who called it, newest first. Look these up in your generated C |

> [!TIP]
> Fault address = a register + a small number (like `ecx` + `0x8` above: `0xCDCDCDCD` + 8 = `0xCDCDCDD5`)? The game read a **field** of a struct through a bad pointer. Find where that register was set.

---

## 2. Check your game's own map first

The ranges below are **defaults for a small game**. Bigger games move things up. Your run prints the real ones near the top of stderr:

```
  Toolkit region: 0x00700000 (image ends 0x006F0000)
  Stack: 8192 KB at Xbox VA 0x00780000 (ESP = 0x00F7FFF0)
  Heap: 48 MB at Xbox VA 0x00F80000-0x04000000
  Contiguous window: 64 MB at Xbox VA 0x80000000
  NV2A register aperture: 16 MB at Xbox VA 0xFD000000 (zeroed, no register semantics)
  MCPX device aperture: 8 MB at Xbox VA 0xFE800000 (APU/AC97/USB/NIC, zeroed)
```

(Numbers here are examples.)

- **A `WARNING:` on any of these lines** means that range failed to map. Crashes in that range follow from it. Fix the warning first.
- **The XBE section table** (also at the top of stderr) tells you which section an address inside the game image belongs to.

---

## 3. Look up the address

### Low memory and the game image

| Xbox VA of fault | Likely cause | What to do |
|---|---|---|
| `0x00000000`–`0x0000FFFF` | **NULL pointer.** The number is the field offset. `RECOMP_TRAP_NULL` makes these fault at the first bad read | Find the global or pointer that was never set. Fix the code that should set it, not the reader |
| Inside the game image (`0x00010000` up to "image ends") | A global that was never set up, or jumping into data | Use the section table. In `.text`: a bad jump. In `.data`/BSS: init was skipped or stubbed |
| Toolkit region, just above the image | Kernel data exports, thread blocks (TLS) | Rare. Check what the game expected there |

### Stack and heap

| Xbox VA of fault | Likely cause | What to do |
|---|---|---|
| Stack range (`0x00780000`–`0x00F7FFFF` by default) | Stack overflow or a corrupted stack | Look for deep recursion or a function that pops the wrong number of bytes. See [ABI checker](Debugging#abi-checker) |
| Heap range (`0x00F80000` up to the end of RAM) | Allocation failed, or the pointer is stale | Check for `xbox_HeapAlloc: out of memory` in stderr |
| `0x04000000`–`0x73FFFFFF` (64 MB RAM) | RAM **mirror**: the same RAM repeated every 64 MB | Fine on a real Xbox. Crash here = a mirror didn't map. Look for `Mirror N: FAILED` at startup |
| `0x76XXXXXX` | A BSS address Windows wouldn't map | See [06-debugging.md](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/pipeline/06-debugging.md#memory-access-violations) |

### Kernel and hardware

| Xbox VA of fault | Likely cause | What to do |
|---|---|---|
| `0x80000000`–`0x83FFFFFF` | **Contiguous window**: physical memory the game asked for. Also holds a fake kernel header at `0x80010000` | Crash here = the window didn't map. Look for `WARNING: contiguous window` |
| Any other address from `0x80000000` up, not listed below | Code expects real kernel memory | Find what it was reading. Usually a kernel structure the toolkit doesn't fake |
| `0xF0000000`+ (size printed at startup) | **Tiled aperture**: RAM again, used for rendering | Crash here = the `Tiled aperture` line is missing or failed |
| `0xFD000000`–`0xFDFFFFFF` | **NV2A GPU registers** | Mapped as plain memory now. Crash here = `WARNING: NV2A aperture` at startup |
| `0xFE000000`–`0xFE0005E7` | **Kernel thunk slots.** Kernel *functions* get these fake addresses | A read here means the game used a kernel export as **data**. Slot = (address − `0xFE000000`) ÷ 4 *(inferred from the code)* |
| `0xFE800000`–`0xFEFFFFFF` | **APU, audio, USB, network** registers | Mapped as zeros, except parts trapped on purpose (the APU with `RECOMP_AC97_READY=1`). Your `main.c` crash handler must call `xbox_VehMmioFault` first. The current template does; older game repos may not |
| `0xFF000000`+ | **Flash ROM** | Mapped as zeros. Crash here = that mapping failed |

### Odd-looking values

| Value | Meaning |
|---|---|
| `0xCDCDCDCD` (or a little above it) | MSVC debug fill: memory never initialized. A little above = a field read through it |
| `0xDDDDDDDD` | MSVC debug fill: memory already freed |
| A random-looking value as a **call target** (like `0x1C45BA68`) | A corrupted vtable or function pointer. Check the ICALL trace |
| A huge host-looking address (`0x00007FF…`) in `fault addr` | The crash is in C code on your PC (an override or the toolkit), not game code. Use the `RIP` and the native stack |

---

## Read next

- [[Debugging]]: the fix loop this page belongs to
- [[Common Issues]]: errors by symptom
- [memory-layout.md](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/technical/memory-layout.md): how Xbox memory is rebuilt on your PC
- [06-debugging.md](https://github.com/sp00nznet/xboxrecomp/blob/main/docs/pipeline/06-debugging.md#memory-access-violations): the source table and common fixes
