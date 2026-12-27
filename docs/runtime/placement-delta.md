# Placement deltas

`src/enhance/placement_delta.{c,h}` reads a stage's placement edits from a
TOML file and applies them to the title's own placement tables in guest
memory. A mod uses it to move, remove or add the enemies, items and props a
stage spawns, without touching game files. It knows no title: the mod gives
the tables and a view of guest memory.

`src/enhance/file_watch.{c,h}` tells the mod when the file changed, so an
edit shows in the running game.

## The tables it expects

A placement set is a table of `u32` slots, one per entry (a stage index, or
a stage and a layer). Each slot points to a header `{ u32 count, u32
records_va }`, or is 0 for an empty entry. Records are fixed-size, with
three `f32` of position and three `f32` of rotation (radians) at known
offsets. The mod describes each set:

```c
static const struct pd_set k_sets[] = {
    /* name      table       entries stride pos rot  cap  live no_adds pool */
    { "enemy",   0x004921E8, 60,     0x5C,  4,  0x14, 34,  0,   0,      0 },
    { "item",    0x00491C18, 60,     0x28,  4,  0x14, 256, 1,   0,      1 },
    { "gem",     0x00491DF8, 60,     0x28,  4,  0x14, 256, 1,   0,      1 },
};
```

- `cap`: the most records one entry may hold after adds (0: no cap). Use the
  size of the pool the game spawns them into.
- `pool`: sets with the same nonzero pool spawn into one store. Entry `e`
  of each counts together against the smallest `cap` among them, since a
  stage loads the same entry of each set (the CLI's `cap_pool`).
- `live`: moves may be written while the stage runs (the game reads the
  record again, or the mod moves the live object itself).
- `no_adds`: the mod cannot show that adds are safe for this set.

## The file

```toml
format = "xbr-placement-delta"
version = 1
game = "blinx2"
release = "7-1"
stage = "M21"
stage_index = 5
auto_restart = true

[focus]
pos = [12.0, 0.0, -40.0]          # where to put the player after a reload

[[edit]]                          # move
set = "enemy"
entry = 5
index = 3
check = "fnv1a32:9c1e22d0"
pos = [10.0, 0.0, -35.5]
rot = [0.0, 1.5708, 0.0]

[[edit]]                          # remove
set = "enemy"
entry = 5
index = 7
check = "fnv1a32:0b44a1f3"
remove = true

[[edit]]                          # add: a clone of another record
set = "item"
entry = 5
add = "crystal-1"
from_entry = 5
from_index = 0
from_check = "fnv1a32:5d0e9a17"
pos = [14.0, 2.0, -38.0]
```

`check` is the FNV-1a 32 of the record's stride bytes as the exporter saw
them, before any edit. A record that no longer hashes the same (another
release, a stale export) refuses its row alone. A file for another game or
release refuses whole. A newer `version` or another `format` is not read.
An unknown key is a warning. A row with no `set`, or a malformed key,
refuses that row alone. `check` is `fnv1a32:` and exactly eight hex
digits, as `xbr extract delta-check` takes it. A `pos` or `rot` with a
number a guest f32 cannot hold (nan, inf, or past FLT_MAX) refuses its
row; such a `focus.pos` drops the focus, with a warning. Nothing
malformed reaches guest memory.

## Calls

| Call | Does |
| --- | --- |
| `pd_parse(text, name, &d, err, n)` | Reads the file. -1: not a delta at all. Malformed rows come back refused, each with `why`. |
| `pd_validate(&d, game, release, sets, n, &mem, err, n)` | Checks the file and each row against memory. Call it on unpatched tables. -1: refused whole; else the rows refused. |
| `pd_apply(&d, sets, n, &mem, &arena, &journal, flags)` | Writes the valid rows. `PD_APPLY_LIVE`: moves in live sets only, the rest `PD_ST_PENDING`. |
| `pd_revert(&journal, &mem)` | Writes back every replaced byte, newest first. |
| `pd_journal_write(&journal, &mem, va, src, n)` | The mod's own write (a copy it moves again, a slot it repoints again), journalled so `pd_revert` undoes it too. |
| `pd_fnv1a32(p, n)` | The record hash, for exporters and traces. |

Moves write the record in place. An entry with removes or adds is copied
into the arena (a block of guest memory the mod owns): header, the records
it keeps, then the clones. Its table slot is repointed. The original records
stay where they were, so objects that already point at them stay valid.
After `pd_revert` the arena holds copies nothing points at; set
`arena.used = 0` at the next stage load, before the game reads the table.

A reload is: `pd_revert`, `pd_parse` the new text, `pd_validate`,
`pd_apply`. Applying the same file after a revert gives the same bytes.

## Watching the file

```c
static struct file_watch s_watch;
file_watch_init(&s_watch, path);           /* the file now is the baseline */
...
if (file_watch_poll(&s_watch))             /* once a second from on_frame */
    reload();
```

A change is reported once the file has kept its new stamp (mtime with
the sub-second part where the host has it, and size) over two polls, so a
file still being written is never read. A delete is a change too. Windows
reads the write time to 100 ns (GetFileAttributesEx). Where the time has
whole seconds only (a FAT drive, or a host with no sub-second field), the
stamp also hashes the file's bytes, so two saves of one size in one second
still differ.

Tests: `tests/placement_delta`, `tests/file_watch`.
