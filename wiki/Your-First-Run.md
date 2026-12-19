# Your First Run (no game needed)

> **Level:** Beginner · **Time:** 10 minutes

**TL;DR:** Run the whole pipeline on a tiny test file that ships with xboxrecomp. If this works, your setup is good and you know what each step does.

The file is `tools/conformance/test.xbe`: a 4 KB fake XBE with 5 small functions. It is not a game, so it won't build into something playable. That's fine; this run is practice.

Do [[Set Up Your PC]] first. Run everything from the **xboxrecomp folder**.

---

## 1. Make a practice folder

```
mkdir practice
copy tools\conformance\test.xbe practice\default.xbe
```
Linux/macOS: `cp tools/conformance/test.xbe practice/default.xbe`

## 2. Parse the XBE

Reads the header: sections, kernel imports, entry point.

```
py -3 -m tools.xbe_parser practice/default.xbe --json practice/default_analysis.json
```

**You should see** (shortened):
```
  XBE Analysis Report
  Title ID: 0x12345678
--- Sections (1) ---
   0  .text        0x00011000 0x00000050 ...  PRE, X
--- Kernel Imports (0) ---
JSON exported to: practice/default_analysis.json
```

A real game shows many sections (`.text`, `.rdata`, `.data`, D3D, DSOUND…) and around 100–150 kernel imports. Keep this output; you need the entry point for `main.c` later.

## 3. Find the functions

```
py -3 -m tools.disasm practice/default.xbe --text-only -v
```

**You should see** it end with:
```
  Output written to tools/disasm/output/
Done in 0.00s
```
Then open `tools/disasm/output/summary.json`. It says `"total_functions": 5`. A real game has tens of thousands.

> Run it again and it says `Cache hit - results unchanged`. That's normal. Add `--force` to redo it.

## 4. Label library functions

```
py -3 -m tools.func_id practice/default.xbe -v
```

**You should see** `Unknown: 5 (100.0%)`. The test file has no CRT or engine code. In a real game, a good chunk gets labelled as CRT, XDK or RenderWare.

## 5. Recover calling conventions

```
py -3 -m tools.abi_analysis practice/default.xbe -v
```

**You should see:**
```
abi_analysis: analyzed 5 functions, skipped 0 (no readable bytes)
Wrote 5 ABI entries to .../tools/abi_analysis/output/abi_functions.json
```

## 6. Make a practice game project

Copy the template (this is what a real game repo starts as):
```
xcopy /E /I templates\new-game ..\practice-game
```
Linux/macOS: `cp -r templates/new-game ../practice-game`

## 7. Lift to C

```
py -3 -m tools.recomp practice/default.xbe --all --split 250 --gen-dir ../practice-game/src/recomp/gen
```

**You should see:**
```
Translating 5 functions...
  wrote recomp_types.h (runtime register model)
=== Split Translation Complete (0.0s) ===
5/5 functions (0 failed), 144 lines of C, 1 source files
```

## 8. Look at the C

Open `../practice-game/src/recomp/gen/recomp_0000.c`. Each Xbox function is now a C function:

```c
/**
 * sub_00011000
 * Original: 0x00011000 - 0x0001100E (14 bytes, 7 insns)
 * CC: cdecl, 0 params, returns int_or_void
 */
void sub_00011000(void)
{
    ...
    PUSH32(esp, ebp);
    ebp = esp;
    eax = MEM32(ebp + 8);
    eax = eax + MEM32(ebp + 0xC);
    eax = eax + MEM32(ebp + 0x10);
    POP32(esp, ebp);
    ... esp += 4; return; /* ret */
}
```

This one adds three numbers. `eax`, `esp`, `ebp` are the Xbox CPU registers, kept as variables. `MEM32(x)` reads Xbox memory at address `x`. Why it looks like this: [[How It Works]].

## 9. Run the doctor

```
py -3 tools/doctor.py
```

**You should see:**
```
Recovered functions : 5
Translated functions : 5/5 (0 failed)
Unimplemented insns  : 0
  [INFO  ] bring-up: no known blockers found in supplied artifacts/logs
```

On a real game, this report is your to-do list.

---

## You did it

You ran every pipeline step. With a real game the commands are the same; only the XBE and the numbers change.

**Clean up:** delete the `practice` and `../practice-game` folders.

**Next:**
1. [[Choosing a Game]]
2. [[Game Repo Workflow]]: set up the real game repo
3. [[Getting Started]]: the same steps, on your game, plus building

Something didn't match? See [[Asking for Help]].
