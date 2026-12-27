# Kernel thunk walk

Which words `xbox_kernel_bridge_init()` rewrites around the header-declared
thunk table. A plain buffer stands in for guest memory, so no title is needed.

```
cmake -S tests/kernel_thunk_walk -B build/kernel-thunk-walk
cmake --build build/kernel-thunk-walk
ctest --test-dir build/kernel-thunk-walk --output-on-failure
```

Runs on both hosts. The walk resolves once per process, so each layout is its
own test run.

## What it guarantees

| Case | Layout below the base | Expected |
|---|---|---|
| `halo` | NULL, then ordinals 5, 51, 52 (Halo 2276's run at base-0x10), then data | the three are parked at slots count+2..count+4 and dispatch; the NULL and the data stay |
| `code_below` | code with the high bit set and no NULL (BLiNX 1, Spartan: the tail of XPP) | nothing below the base changes |
| `garbage_after_null` | NULL, NULL, 0xFFFFFFFF, then a valid marker | the scan stops at 0xFFFFFFFF and leaves the marker beyond it |

All three also check that the main run is rewritten and its terminator kept.
Before the fix `code_below` and `garbage_after_null` fail: the walk took any
word with the high bit set for an ordinal.
