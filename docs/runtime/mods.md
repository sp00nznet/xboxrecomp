# Mods: reference

A mod is C code built into a game's executable. It reads and steers the guest
through one small API, `src/enhance/mod.h`. It exists only with
`XBOXRECOMP_ENHANCE=ON`.

This page is the map: what belongs in a mod, the contract, how a mod reaches the
build as a package, and every call with a link to its full rules in
[config.md](config.md#mods). For a first mod, read [Write a mod](mod-howto.md).

## What goes where

| It is | It goes |
| --- | --- |
| A feature that needs no game address or game code (scaling, filters, shaders, texture packs, pacing, overlay) | The toolkit, on for every game with no per-game code. Not a mod. |
| A feature that needs game addresses or game code | A mod in the game's repo, over this API. Off by default. |
| A fix for a crash in the stock game | The game's `src/fixes`, on by default. Not a mod. |
| Part of a mod that any game could use | The toolkit, called through this API. The mod keeps the game's addresses. |

I keep game facts out of the toolkit: every address lives in the game's repo,
and every toolkit layer (the HUD table, for one) takes them as data.

## Contract

- **Source contract, not a plugin ABI.** A mod is linked into the executable and
  built against the toolkit its game pins. There is no loader and nothing to
  stay compatible with across builds.
- **`XBOX_MOD_API_VERSION`** rises when `struct xbox_mod_api` gains members.
  Members are only added, never moved or changed in meaning.
- **`XBOX_MOD_DESC_VERSION`** rises when the descriptor gains a field or a kind.
  The toolkit reads only what `desc.size` covers.
- **A mod guards to the newest member it uses.** It compiles to a NULL accessor
  below that, so a game on an older toolkit still builds and runs without it:

  ```c
  #if defined(RECOMP_ENV_HAVE_ENHANCE_KEYS) && defined(__has_include)
  #  if __has_include("mod.h")
  #    include "mod.h"
  #    if XBOX_MOD_API_VERSION >= 7   /* the newest thing this mod calls */
  #      define MY_MOD 1
  #    endif
  #  endif
  #endif
  ```

- **Stock stays stock.** With every mod off a run prints `[ENHANCE] mods=none`,
  and the goldens depend on it. A mod defaults off, unless it does nothing on the
  stock configuration (a widescreen HUD mod at 4:3).
- **A mod only talks to the toolkit through `api`.** Its settings go through the
  descriptor, not `recomp_env` or `api->cfg_*`.
- **The descriptor is data.** The menu and the dump read it without running the
  mod's code, so a mod off or never inited still shows on the Mods page.

## What the game gives a mod

| The game does | So that | Where |
| --- | --- | --- |
| `xbox_mod_register_table(table)` before `xbox_enhance_init`, or `xbr_mods_register()` from the generated table ([Packages](#packages)) | The toolkit knows the mods. The table is NULL-terminated and fixes their order. | `main.c` |
| `xbox_mod_frame()` once per guest frame, on the guest's thread | `on_frame`, `on_enable`, `on_setting` and the HUD layer run. Nothing else drives them. | A wrapper around the game's per-frame function, in `recomp_manual.c` |
| In its own pad glue, after its merge: `xbox_enhance_pad_filter`, `xbox_enhance_pad_seen` and `xbox_mod_input_captured()`. A game on `xbox_InputGetState` gets all of this from it. | Actions see the host pad, consumed chords leave the state, and `input_capture` and `control_value` work. | The pad glue |
| `game.toml [mods] hook_functions` | `api->hook` has slots. | `game.toml`, then `analyze` and `recomp` |

A game with none of these still runs. It prints `mods=none`.

## The mod

```c
struct xbox_mod {
    const char *name;                          /* the id: the keys, the log, the Mods page */
    int (*init)(const struct xbox_mod_api *);  /* non-zero: left out, its registrations dropped */
    void (*shutdown)(void);                    /* may be NULL */
    const struct xbox_mod_desc *desc;          /* what it is and reads; NULL for a v2 mod */
    uint32_t needs;                            /* XBOX_MOD_NEED_*; a declaration for now */
    const char *follows;                       /* a key that turns it on; the mods= line only */
    uint32_t flags;                            /* v16: XBOX_MOD_HIDDEN */
};
```

**When it inits.** `mods."<id>"` is true (the default) and either it has no enable
setting or that setting is on. With the setting off, `menu.enabled` on and the
setting's live class `ENHANCE_LIVE`, it inits *dormant*: its hooks stay silent
until the menu turns it on. Otherwise it does not init.
[Full rule](config.md#the-descriptor-v3).

**A third-party package** (v14, [origins](#origins-v14)) inits only when
`mods."<id>" = true`. Without that key it does not init at all, whatever its
descriptor says, so a player's mod never runs because it was built in. The key
also turns its enable setting on when no config row, env row or
`display.aspect` sets that setting, so one key runs the mod.

**A hidden mod** (v16, `flags = XBOX_MOD_HIDDEN`) is the game's own glue: it
inits and runs whatever `mods."<id>"` says, and nothing lists it (no Mods page
row, status panel or dump entry). It has no player input: `action_register` is
refused. A failed init shows in the log only. For a mod whose only switch
is a toolkit setting elsewhere, so the Mods page does not offer a second one
that does nothing. No descriptor, and not in a third-party package: either
fails the mod. [Full rule](config.md#mods).

**Threads.** `on_frame`, `on_enable` and `on_setting` run on the guest's frame
thread. Hooks run on whichever guest thread made the call. `batch_filter` runs on
the render thread. `setting`, `status`, `log` and `active` are safe from any
thread.

## The API

`v` is the API version that added it. All of it is in
[config.md](config.md#mods); the links go to the long rules.

| Member | v | When | What |
| --- | --- | --- | --- |
| `mem`, `XBOX_MOD_MEM32`, `XBOX_MOD_MEMF` | 1 | From the first frame or hook | Guest memory. 0 during init. |
| `cfg_*`, `cfg_bind_env` | 1 | Any | Config getters. A mod with a descriptor uses `setting` instead. |
| `log` | 1 | Any | One `[MOD <name>]` line. |
| `on_frame` | 1 | Init | Called from `xbox_mod_frame`. Up to 16. Keeps being called while the mod is off. |
| `input_state`, `input_capture` | 1 | Frame | The title's last port 0 read; take port 0. |
| `batch_filter` | 1 | Init | Skip a draw, by program hash and state. Up to 8. |
| `action_register`, `action_pressed`, `action_down`, `actions_arm` | 2 | Init, then frame | Host actions. A descriptor control registers its own. `actions_arm(enable key)` keeps them and the panel working with the menu off. |
| `menu_add` | 2 | Init | An extra item on the mod's list. Up to 32. Static. |
| `on_enable` | 2 | Init | The Mods page's toggle, at the next frame. Must be idempotent. |
| `toast` | 2 | Any | A short message on screen. |
| `setting`, `on_setting` | 3 | Any, init | A descriptor setting's value, and its changes. |
| `control_action` | 3 | Init, frame | A control's action id. The toolkit registers it before `init`. |
| `control_value` | 3 | Frame | A control's value while captured. |
| [`hook`](config.md#hooks-v4) | 4 | Init | Callbacks around a guest function with a slot. |
| `active` | 4 | Any | "Doing something now", for the `mods=` line. |
| [`hud_table`, `hud_apply`, `hud_restore`, `hud_capturing`](config.md#hud-table-v5) | 5 | Init, hook | The game's HUD table, and moving its elements on wide displays. |
| [`guest_call`, `guest_alloc`](config.md#guest-calls-v6) | 6 | Hook, frame | Run a lifted function; a block of guest memory. |
| [`glyph_name`, `status`](config.md#glyphs-and-the-status-panel-v7) | 7 | Any | Name a binding; the mod's status panel. |
| [`draw3d_*`](config.md#3d-debug-draw-v8) | 8 | Frame | World-space triangles and lines over the frame. |
| `input_capture_try`, `on_capture_lost` | 9 | Any, init | Take port 0 with an answer (refused while a pad recording plays); told when a playback takes it away. |
| `action_pad_fireable` | 10 | Any | Let a pad recording fire an action (`!<name>`) and a record write its fires. |
| `input_watch` | 11 | Any | Read port 0 through `control_value` without taking it: the title keeps its pad. |
| `in_eax`, `in_ebx`, `in_esi`, `in_edi`, `in_ebp` in a hook's call | 12 | Hook | The guest registers at entry, read-only, for custom conventions. |
| [`host_image`, `file_read`](config.md#host-images-and-file-reads-v13) | 13 | Init | The mod's own image for a texture; the bytes of a guest file as it is read. Both follow the mod's state. |
| (no member) | 14 | | The title's side gains `xbox_mod_register_origins`: [origins](#origins-v14). Nothing changes for a mod. |
| [`tilt_recentre`, `tilt_gate`](config.md#tilt-steering) | 15 | Any | Tilt steering: take the phone's pose as straight ahead now (a race starting); shut tilt while the player is not driving (a game whose menus read that stick). Both do nothing while tilt is off. |
| `struct xbox_mod.flags`, `XBOX_MOD_HIDDEN` | 16 | | A mod that runs but is never listed or switched; `mods."<id>"` is ignored. No descriptor, not third-party. |
| [`wheel_direct`, `wheel_read`, `ffb_claim`, `ffb_set`, `ffb_jolt`](config.md#wheels-and-force-feedback-v17) | 17 | Init, any | A racing wheel: steer the car from its angle (direct steering), and drive its forces. Every call is a no-op with no wheel bound. |
| `struct xbox_mod.flags`, `XBOX_MOD_LOCKSTEP_SAFE` | 18 | | The mod keeps two netplay peers in step ([netplay](netplay.md#mods)). A session's run holds a mod without it off for that process, its rows locked and the config unchanged (hidden glue without it still refuses, named). |
| `state_exclude(lo, hi)` | 18 | init | Guest memory that only shapes this machine's picture, left out of a netplay session's state hash (up to 8 ranges; the handshake compares them). |

`mod.h` heads each version's members "check size before using these", and
`config.md` asks it of `glyph_name` and `status`. At or below a mod's guard
version, the guard settles it, because the game's pin fixes the toolkit, so the
check is optional there; `templates/mod/demo_mod.c` shows the form on `status`. A
member above the guard always needs one.

## The descriptor

```c
struct xbox_mod_desc {
    uint32_t version, size;                     /* XBOX_MOD_DESC_VERSION, sizeof */
    const char *title, *summary, *author, *version_text;
    const struct xbox_mod_setting *settings;  uint32_t n_settings;
    const struct xbox_mod_control *controls;  uint32_t n_controls;
};
```

**Settings.** `{ name, key, env, aliases, label, help, unit, kind, live, flags,
def, lo, hi, step, choices }`.

- `name` is the local name. The config key is `mods."<id>.<name>"`, flat under
  `[mods]`, unless `key` names a legacy one.
- `kind`: `XBOX_SET_BOOL`, `XBOX_SET_INT`, `XBOX_SET_FLOAT`, `XBOX_SET_ENUM`, and
  `XBOX_SET_LINK` for a toolkit item shown on the mod's page (descriptor 2).
- `live`: `ENHANCE_LIVE` reaches the mod through `on_setting`; a restart class
  only records the value.
- `flags`: `XBOX_SET_ENABLE` makes it the mod's Enabled switch. One per mod.
- Order: `env` > user file key > user file aliases > defaults file key > defaults
  aliases > `def`. Clamped to `lo..hi` and snapped to `step`, with one log line
  per change.

**Controls.** `{ id, label, help, when, kind, defaults, aliases, env }`.

- `kind`: `XBOX_CTL_ACTION` (a host action: `control_action`), `XBOX_CTL_BUTTON`
  and `XBOX_CTL_STICK` (read with `control_value` while captured), `XBOX_CTL_INFO`
  (a line of help on the page).
- `defaults`: a NULL-terminated list of bindings. A key the toolkit keeps for
  itself is refused with one log line (`F10` opens the menu, `F9` releases the
  mouse).

A bad descriptor refuses the mod with one line, and it never inits.
[Rules](config.md#the-descriptor-v3).

## Reaching the game

| Need | Use | Costs |
| --- | --- | --- |
| Read or write a value once a frame | `on_frame` + `XBOX_MOD_MEM32` | Nothing in the game's code |
| Run around a function, read its arguments, change its return, skip it | `hook` + a `[mods] hook_functions` entry | Regenerate; one load and a branch per call |
| Move HUD elements on wide displays | `hud_table` + a [HUD table](config.md#hud-table-v5) | Hook slots for the table's wrappers |
| Call a game function | `guest_call` | Only from a hook or a frame |
| Something a hook can't express: a frame's start, a read of the caller's frame | A wrapper in the game's `recomp_manual.c` | That function has one owner: no hook slot on it, and a mod off still goes through it |

Prefer the top of the table. [Write a mod](mod-howto.md#reach-the-game) has
how to do each.

An address belongs to one release. A game with `[pipeline] names` keeps them in
`config/names.toml` (per release, read through `XBR_VA` and friends), and a mod
that can go without one guards it with `#if XBR_HAVE(name)`. See the CLI's
`docs/names.md`.

This needs CLI v0.21.0 or newer and a toolkit whose `recomp` takes `--names`. The
public toolkit tags up to `blinx2-v0.14.0` don't, and `recomp` stops and says so.
On those pins a mod uses plain addresses, in named `#define`s.

## Config and tools

| | |
| --- | --- |
| `mods."<id>" = false` | Leaves a mod out at start (ignored for a hidden mod, v16). |
| `mods."<id>" = true` | Starts a third-party package (off without it, v14), and turns its enable setting on unless a row sets it. |
| `mods."<id>.<name>"` | A setting. |
| `RECOMP_MODS_DESCRIBE=json` | Writes every descriptor [as JSON](config.md#the-descriptor-dump) and exits. No mod inits. |
| `RECOMP_DEBUG=mod_set_at=<frame>:<key>=<value>,...` | Changes a setting at a frame, to test without the menu. Needs the actions tick armed, by the menu or by a key on. |
| `[ENHANCE] mods=` | [What runs now.](config.md#the-mods-line) A third-party package prints as `name*`. |

## Packages

A mod can live as a *package*: a folder with a `mod.toml` manifest, its sources,
a README and its hook entries, built by the game's CLI (`<game> mods ...`; the
CLI's docs have the manifest and the commands). A game's own mods are
*built-in* packages, kept in its `mods/` folder. A player adds *third-party*
packages to a mods folder outside the game tree. The toolkit's side is below.

### The generated table

The CLI turns the build set into `<out>/mods/xbr_mods.c`, a table of
`struct xbr_mod_entry` (`order`, `id`, `get`, `third`) in `(order, id)` order,
with two functions from `src/enhance/xbr_mods.h`, and a merge there for a game
that keeps hand-written mods:

| Function | Does |
| --- | --- |
| `xbr_mods_register()` | Registers every entry whose accessor gives a mod, with its origins (v14), before `xbox_enhance_init`. |
| `xbr_mods_entries(&out)` | The generated entries, in order. |
| `xbr_mods_register_with(own, n)` | The way to merge (the port, D15): the game's own mods, as `struct xbr_mod_entry` rows with an `order`, and the generated entries become one table in `(order, id)` order, registered with its origins in the same call (`xbox_mod_register_merged`; the game's own are never third-party). An own entry with a package's id is dropped, the package kept, with one log line; past 64 built mods the rest are left out in merged order, one line each. Before `xbox_enhance_init`. |

The toolkit keeps only the last table given, so a game cannot register the
generated table and its own. Merging by hand and calling
`xbox_mod_register_table` is not enough: `register_table` leaves the origins as
they were, so with none every third-party package runs by default, and after an
`xbr_mods_register()` its origins mark the wrong entries.

A game with no package gets a table with no entries; it compiles and registers
nothing. With the enhancements layer off no table is compiled and the two
functions do not exist, so the game calls them only under `XBR_HAVE_MOD_TABLE`
(defined by `xboxrecomp_mods()` when it adds the table) or
`RECOMP_ENV_HAVE_ENHANCE_KEYS`:

```c
#ifdef XBR_HAVE_MOD_TABLE
    xbr_mods_register();
#endif
    xbox_enhance_init(".", NULL);
```

### xboxrecomp_mods()

`cmake/xboxrecomp_mods.cmake`, included by the toolkit's `CMakeLists.txt`. The
game calls it once after `add_subdirectory(xboxrecomp)`, so an older toolkit
stops the configure instead of building without mods:

```cmake
if(COMMAND xboxrecomp_mods)
    xboxrecomp_mods(blinx1_recomp)
else()
    message(FATAL_ERROR "this toolkit has no xboxrecomp_mods(); set XBOXRECOMP_DIR to one that does")
endif()
```

`xboxrecomp_mods(<target>)` reads:

1. `XBR_MODS_CMAKE`, which the CLI passes as `-D`: the build set it generated. A
   relative path is the build tree's.
2. Else `<game root>/mods/xbr_mods.builtin.cmake`: the game's tracked table of
   its built-in packages (`<game> mods generate --builtin` writes it). A
   configure that never runs the CLI, Xcode for iOS or a hand `cmake`, still
   builds every built-in.

With neither file it stops. With `XBOXRECOMP_ENHANCE` off it does nothing at
all: no source, no define. (`LIST <file>`, `BUILTIN <file>` and `SLOTS <file>`
stand in for the second and for the slot file, for tests; `XBR_MODS_CMAKE` still
comes first.)

It adds the table and every package source to the target, each source with its
own package's include dirs and defines only, and `XBR_HAVE_MOD_TABLE=1`.

**Paths in the exe.** A package outside both the game tree and the build tree
(a player's mods folder), and a generated folder outside both, are staged
first: every file of the package but its dot entries (`.git`) is copied, only
when it changed, to `<build>/xbr_mods/t/<target>/pkg/<id>/`. A link to a folder
is not followed: it is skipped with a warning. A file deleted or renamed in the
package (by case only, too) leaves that copy at the next configure, before the
copy is made, and so does a package that left the build set, so a deleted
header fails the build as it would in place. The table goes to
`<build>/xbr_mods/t/<target>/gen/` and the env header, when its own folder is
outside both trees, to `<build>/xbr_mods/env/` (removed when no call stages
one), and the copies are compiled. A package id must match
`[A-Za-z_][A-Za-z0-9_]*`, or the configure stops. So no file name, object name (CMake names objects
after the source's path), `__FILE__` or debug info refers to the original
folder; this holds for `-g` builds, the macOS debug map and a Windows PDB's
module list too. `-ffile-prefix-map` makes `__FILE__` and the debug info read
`mods/<id>/...` and `mods-gen/...`. What can remain is the build tree's own
path (the object names in a macOS debug map, for one), the same as for every
other source of the game; `cmake/reproducible.cmake` handles that tree as it
does today, and this adds nothing to it. A package in the game tree or the
build tree is compiled where it is. `tests/mods_cmake` builds a `-g` binary
from a folder beside the build tree and finds no byte of that folder's path in
it, with or without the leading `/`. The list file, every staged file (and
the package folders' listings, dot entries left out, so git activity does not
re-run the configure), the env header and the slot file are configure
dependencies, so a change re-runs the configure. A debugger shows a staged
package's sources as `mods/<id>/...`: give it a source map from `mods` to the
mods folder (`settings set target.source-map mods <folder>` in LLDB) to step
through them.

**The list file**, schema 1, is CMake that only sets variables. A relative path
is relative to the list file's folder; a package's sources and include dirs are
relative to its `DIR`. Every package sets all four of its variables (`""` for
none), so a caller's variable of the same name never leaks in:

| Variable | Holds |
| --- | --- |
| `XBR_MODS_SCHEMA` | `1`. Another value stops the configure. |
| `XBR_MODS_TABLE` | The generated table, `xbr_mods.c`. |
| `XBR_MODS_PACKAGES` | The package ids, in `(order, id)` order. |
| `XBR_MODS_PKG_<id>_DIR`, `_SOURCES`, `_INCLUDES`, `_DEFINES` | One package. |
| `XBR_MODS_ENV_HEADER` | `recomp_env_mods.h`, when a package has env rows. One per program: a second call naming another stops. |
| `XBR_MODS_REQUIRED_SLOTS` | `mod\|VA\|name` per hook slot a built-in needs. |
| `XBR_MODS_SLOTS_FILE` | The generated slot file; default `<game root>/src/recomp/gen/recomp_hook_slots.c`. |

**Required slots.** A hook needs a slot from generation, and a CLI that does not
merge packages generates slots only from `game.toml [mods] hook_functions`.
`xboxrecomp_mods()` checks each required slot is in the slot file (it matches
the text `{ 0x%08Xu,` that the CLI's slot writer emits) and stops,
naming the mod and the VA, when one is missing, so a stale `gen/` fails the
configure instead of shipping a mod whose hook is refused.

### Env rows from packages

A third-party package's env rows come from the CLI's `recomp_env_mods.h`, which
defines `RECOMP_ENV_MOD_KEYS(X)` in the same row format as the game's keys.
`xboxrecomp_mods()` puts its folder on `recomp_env`'s include path and defines
`RECOMP_ENV_HAVE_MOD_KEYS` there, both PUBLIC, so the toolkit's TUs (`mod.c`'s
env lookup) and the game's agree on one table. `recomp_env.h` takes the rows
after the toolkit's and the game's, so no id moves when a package comes or goes.
With the define set and no header the build stops with an `#error`. A row is
named `RECOMP_<ID>` or `RECOMP_<ID>_...` (`<ID>` the package id in upper case),
so it cannot take a toolkit or game key; the CLI checks it. A built-in's rows
stay in the game's `recomp_env_game.h`.

### Origins (v14)

`xbox_mod_register_origins(third)` takes one flag per table entry, non-zero for
a third-party package, before `xbox_enhance_init`; the generated table calls
it. For such an entry:

- `mods."<id>"` defaults to false: the mod is not inited unless the config turns
  it on, with or without a descriptor, and even when its enable setting defaults
  on or the menu could switch it live.
- `mods."<id>" = true` also turns its enable setting on (true, or an enum's first
  choice that is not its default) when no config row, env row or
  `display.aspect` sets it. Its source reads `switch`. A row that sets it off
  wins, and so does the player's choice on the Mods page.
- The `mods=` line prints it as `name*`, so a golden tells a player's mod from a
  stock run.
- The Mods page's toggle writes `mods."<id>" = true` (on) or removes it (off;
  `false` only when the defaults file sets it true), as well as the enable
  setting. Its stock is the defaults file's `mods."<id>"`, else off, so Reset
  leaves the mod off. When the enable setting is forced, by its env row or by
  `display.aspect`, the toggle is still switchable: it shows and writes
  `mods."<id>"` alone, and Save leaves the forced setting out. So at 16:9 the
  player turns on an aspect-following package from the menu, for the next
  start.

With no origins call, or all flags 0, a start behaves and prints as API 13 did.

**What it costs.** `tests/mod_hook_cost` prints the ns per call of a direct
call, a slot no mod hooked, a slot with a dormant mod's hook and one with a
running empty hook.

## Helpers

| Helper | For |
| --- | --- |
| [`placement_delta`](placement-delta.md) | Move, remove or add a stage's placements from a TOML delta, with a journal to undo it. |
| `file_watch` ([placement-delta.md](placement-delta.md#watching-the-file)) | Notice a file another program saved, once it stopped changing. |
