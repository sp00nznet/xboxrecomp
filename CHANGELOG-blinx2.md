# blinx2/portability changelog

This branch is apexJCL's fork of xboxrecomp that BLiNX 2 and Burnout 3 build
against: upstream plus POSIX hosts (macOS, Linux), a Metal backend and fixes
that have not reached upstream yet. Its releases are the `blinx2-vX.Y.Z` tags;
upstream's own versions are listed in the README's Changelog. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/). Entries start at
blinx2-v0.3.2; earlier tags are described by their commits.

## [Unreleased]

## [blinx2-v0.18.2] - 2026-12-27

### Added
- LAN discovery for netplay: a waiting host answers broadcast probes from
  sources on the same network, and the Netplay page lists the hosts it
  hears, so joining needs no typed address. On by default
  (`net.discover`); no socket is opened in normal play or goldens.
- A netplay session's run holds off the mods that cannot stay in lockstep
  (a toast and a log line say which) instead of the handshake refusing the
  session. The player's config is never written, and a normal run keeps
  the mods as set; the lockstep-safe mods are still compared at the
  handshake.
- Session audio goes through a pitch-keeping time stretch (WSOLA,
  bit-exact at tempo 1), so co-op below full speed no longer starves the
  audio queue several times a second or plays 5% off pitch. XAudio2 fades
  only at its last queued buffer. Stock single player is unchanged.
- `det.pipe` (opt-in; a session never turns it on, and both players of a
  session must set it alike): in deterministic mode the render half of the
  pushbuffer walk runs on its own thread over a copied segment while the
  guest runs; the copy guard keeps it from reading memory the guest
  rewrote. RAM hashes match the stock walk on Metal, D3D11 and the Steam
  Deck, and with the speed round it is faster than the stock walk (BLiNX 2
  2P replay: 5-24% more flips a second).
- Deterministic scheduling: a condition variable per ring slot and device
  (direct wakes), the APU's frames of a step granted at once, and on
  Linux and Windows the deterministic threads pinned to one CPU
  (`det_affinity=auto`). Deterministic replays run 8-30% faster; guest
  state is unchanged.
- Occlusion counts at guest resolution above 1x (`occ_grid`, on by
  default above 1x): only the host pixels on guest pixel centres count,
  so flare tests give the same result at every render scale and peers at
  different scales agree. 1x is bit-identical.
- Android: the window asks for a 60 Hz display mode, the menu caps
  `render.scale` by memory, and a thread placement Android refused behind
  the lock screen is retried at resume. A scripted run on a debuggable
  build shows over the keyguard.

### Fixed
- A render scale past the screen's now smooths edges: on D3D11 and Metal,
  under `present.surface = "window"` (the default outside gamescope), a
  frame larger than its place on the screen (a 4:3 frame at scale 4 or
  more on a 1440-line screen) is averaged down instead of sampled once a
  pixel, which skipped host rows and drew 4x, 5x and 6x with the same
  jaggies, only slower. Under `"internal"` (gamescope, the Deck's Game
  Mode) the compositor still scales the frame with its own filter. Scale
  1 is unchanged.
- Above 1x the occlusion settle budget follows the render scale (8 ms a
  1x step, at most 32 ms), so a game that culls on last frame's results
  (BLiNX 1) no longer draws a culled object for a frame as a huge
  translucent plane or white band at high scales.
- Deterministic mode no longer waits on the wall clock in the APU
  sequencer hold or the voice-lock wait, and a desync no longer freezes
  both games: each plays on alone, the session's saves are not copied
  back, and the desync report keeps this peer's bytes of each differing
  page.

## [blinx2-v0.18.1] - 2026-12-25

### Added
- `tools/translation_coverage` classifies every byte of a game's code
  sections (translated, suspect lift, not translated, code not seeded,
  padding, typed data, residue), lists `RECOMP_UNIMPL` sites per function
  and proposes seed rows from entry boundaries. Library blocks come from
  the game's imported XDK names, so the CRT and D3DX code mixed into
  `.text` counts as library.
- `tools/ghidra_naming` builds a game's Ghidra project with its function
  starts seeded and its symbol maps and `names.toml` imported.
- Mod API v18.

### Fixed
- D3D11 never wraps its vertex ring inside a batch: a batch too big for
  one reservation mapped its streams one by one, and a wrap between two
  orphaned the streams already written, so skinned meshes lost their
  weights, colours and UVs for a frame and drew as screen-wide slabs
  (BLiNX 1's ice stages). Each batch now takes one map for all its
  streams and indices, and a batch larger than the ring grows it. Metal
  waits for the last committed command buffer before it resets its rings.
  Debug key `RECOMP_PB_RING_STRESS=N` forces a wrap every Nth batch.
- Analysis no longer lifts switch-table runs as functions: a jump table
  after an MSVC filler started a pseudo-function on its words, and an
  alias seeded as `not_function` could come back from the tail-jump
  passes. Games lose a few such starts at their next regeneration (BLiNX 2
  11, BLiNX 1 3, Breakdown 12, Auto Modellista 5, Burnout 3 2, SSX 3 1);
  no real function is lost or changes its end.
- `div` and `idiv` are defined for a zero divisor and for `INT_MIN / -1`
  (the arm64 results), so x86-64 hosts no longer die on SIGFPE there and
  every host computes the same value. arm64 output is unchanged.
- Exit hooks gain a begin stage that runs when the window closes, before
  the presenter stops.

## [blinx2-v0.18.0] - 2026-12-24

### Added
- Upstream xboxrecomp v0.19.0 ("Out of Turn") is merged. Where both sides
  fixed the same thing, upstream's fix is taken: narrow `div`/`idiv` and
  the divisor read once, the 32-stack worker cap that stops with a
  message, TryEnter on Enter's lock, `CS_WATCH` in either mode, XAudio2 at
  6 x 512 buffers. This fork keeps its own pushbuffer executor and pad
  record/script sessions; upstream's CPU rasteriser and fixed-function
  work on its executor are not ported, and its combiner fast path is left
  out (its equivalence test fails against this fork's evaluator).
- Cross-host determinism for online co-op: with `deterministic` on, a
  two-player record replays to the same per-poll state hash on arm64
  Metal, x86-64 D3D11 (Windows and Proton) and native Linux. x87
  transcendentals come from vendored musl (MIT, `third_party/musl-math`),
  `rcpss`/`rsqrtss` are exact, default NaNs are written as x86's
  indefinite on arm64, file attributes match across hosts, and occlusion
  results are always waited for (2 s bound) with a boolean visible/hidden
  rule in the deterministic profile. `tools/det/compare.py` finds the
  first poll where two runs part. Deterministic mode now runs faster than
  real time on the GPU backends.
- Force feedback for wheels: SDL haptics driven from a 100 Hz force
  thread, with safety mutes and a runaway guard, a Wheel page in the menu
  for setup and a test pull, and mod API v17 so a game's mod can supply
  forces. Virtual-wheel tooling tests it without hardware.
- A touch layout editor in the menu: move, resize, add and remove touch
  controls, save layouts and pick the active one (`touch.active_layout`),
  with no file editing.

### Changed
- `-ffp-contract=off` for the toolkit, the game and its generated code on
  every build: the Pentium III never fused a multiply and an add, and
  arm64 builds now round as x86 does, at no measurable cost.
- The pushbuffer walker runs `ARRAY_ELEMENT16` indices as runs, and the
  vertex-constant generation moves only when a constant changes: about
  14% less walker time in heavy Auto Modellista races, with byte-identical
  frames.

### Fixed
- The saves import reads zips made by Windows' and macOS' own zippers,
  which deflate: a bounded inflate with size and CRC checks, the 16/64 MiB
  caps on the declared sizes before anything is inflated, and bytes after
  the final block counted as damage.
- `rol`/`ror` by `cl` with a destination in `ecx` reads the count for the
  carry flag before the write. No current game's generated code changes.
- `kernel_cs_wakeup` runs on POSIX hosts too.

## [blinx2-v0.17.5] - 2026-12-09

### Added
- Wheels, pedal sets and flight sticks that SDL does not map as a gamepad
  can drive a player's pad: the menu's "Wheels and joysticks" page binds
  each axis (turn the wheel or press the pedal), with range, dead zone,
  invert, pedal and minimum output per axis, saved per device as
  `[input.joy.<vid_pid>]`. An unbound device is listed but never opened,
  so stock runs and gamepads are unchanged; `input.joysticks`
  (`RECOMP_INPUT_JOYSTICKS`) turns it off. This first phase covers the SDL
  hosts (macOS, Linux and the Deck, Android); Windows comes later.
- Tilt steering on phones: on Android and iOS the accelerometer and
  gyroscope can drive one stick axis of player 1, with dead zone, range,
  smoothing, invert and a re-centre button. It is offered only in games
  that opt in and is off by default; a real pad always wins, and the touch
  stick holds the axis while touched. The `[tilt]` keys, a Controls-page
  group and mod API v15 (`tilt_recentre`, `tilt_gate`) come with it.
  Desktop builds never start the sensors.
- Mod API v16: a mod can be hidden. It runs, but has no Mods row, status
  panel or dump entry and no player switch, for a game's own helper mods.
  A hidden mod with a descriptor, or from a third-party package, is
  refused. No existing mod sets it.
- An ASTC stock-texture cache for GPUs without BC textures (pack format v7,
  `textures.stock`, `RECOMP_TEXTURES_STOCK`): the game's own textures
  transcoded at their size, answered after the HD pack misses. On a
  Mali-G57 phone a stage load spends 16 ms on textures instead of 120 ms.
  GLES only; D3D11 and Metal ignore ASTC entries. Opt-in.
- GLES shader warm-up: programs are made on a compile thread from a
  per-game warm list, so a phone's second visit to a stage has no
  first-time compile hitches, also after a render-scale change.
  `RECOMP_GLES_WARM` (on by default on the GLES backend) turns it off.

### Changed
- GLES on Android: one shared fence for the frame's visibility tests,
  ranged index draws and a zero-copy present through an AHardwareBuffer,
  about 5 ms less GPU time a frame on a Mali phone. Desktop and
  deterministic runs keep their old fence placement.
- Guest CPU hand-offs wake only the thread that can take the CPU, not
  every waiter, and on Android the guest threads run on the big cores. Auto
  Modellista's intro on a phone goes from 16-25 to 53-56 flips/s; the
  order, quantum and windows are unchanged elsewhere.
- The touch controls are drawn from cached pieces, so moving the stick
  no longer costs frames, and the Android APK is a release build by
  default (a debuggable one on request).
- `render.scale` has no fixed top: the 1..4 cap is gone, so the scale is
  the player's choice. Only the GPU's limits lower it (its largest texture
  side, fitted to the game's largest display mode), with one log line; the
  menu and a save keep the value asked for. Each step multiplies GPU
  memory and fill, so a high scale can run out of either first.

### Fixed
- The recompiler's zero-flag test after two paths join (both set ZF from
  their result) reads the result, not the register, which a `mov` between
  the join and the jump could change. BLiNX 1's Dust Keeper now opens
  from either start spot instead of always the same one; BLiNX 2 has a
  dozen sites that now behave as on hardware. Games must regenerate.
- `xchg` with a memory operand is atomic, as x86 locks it, so two host
  threads can no longer both take a guest try-lock (BLiNX 2's ADX one).
  Device-register addresses keep the plain load and store.
- Shifts by `cl` leave the flags alone at a masked count of zero, as on
  x86.
- Memory read-modify-write instructions read their operand once, and
  `div`/`idiv` read the divisor once, which fixes `div eax`.
- An APK built on Windows finds its bundled defaults: the asset list was
  written with CRLF, so a Windows-built APK had no launch page, menu or
  game touch layout.

## [blinx2-v0.17.4] - 2026-12-04

### Added
- An OpenGL ES 3 backend, the phone's GPU path: BLiNX 1 runs on an
  Android phone (Mali-G57) at the game's 30 flips/s. It carries GLSL ES
  twins of the Metal shader emitters, exact occlusion counts, a
  program-binary cache across launches, render scale, Hor+, `render.snap_2d`
  and `render.aniso`, and rebuilds after a lost context. On Android it is
  built and is the default backend; a device without ES 3 draws on the CPU
  with one log line. Texture packs do not apply on it yet.
- The launch page: the in-game menu opens on a new Start section before
  the game starts, with the common settings, and Start game saves and
  boots. `prelaunch.show` (`RECOMP_PRELAUNCH`) defaults on for Android, iOS
  and iPadOS and off on every desktop, so stock desktop runs are
  unchanged. The page turns itself off after the first launch, and
  turned back on it shows at every launch.
- Mod API v14: a mod's origin (the game's own or a player's package), with
  a player's package off until `mods.<id> = true`, and `xboxrecomp_mods()`
  in CMake, which compiles the CLI's list of mod packages into a game with
  no per-game CMake and wires each package's settings into `recomp_env`.
  With no packages the toolkit behaves as at API 13.
- Texture packs match a mipped texture by the hash of its level 0 after an
  exact miss, so a pack built from the game's files finds the textures a
  game re-encodes or rebuilds the small levels of, with no dump. An exact
  entry still wins. `RECOMP_DEBUG=tex_pack_exact` turns the fallback off;
  level-0 hits are counted on the Pack page, and dump sidecars gain
  `top_hash`. The pack format is unchanged.

### Changed
- The Android APK builds on a Windows or Linux host as on the Mac: the
  APK steps run d8 and apksigner through the JDK instead of the
  build-tools' shell wrappers.
- Merged draw batches stay merged across plain state writes that return
  to the same state, on every backend.

### Fixed
- The recompiler's `rep stosb` checks its range: a fill reaching the
  hardware windows (the APU's MMIO) is a run of MMIO stores instead of a
  fatal, and a fill that wraps the 32-bit address no longer runs off the
  host mapping. `rep stosd` and `rep stosw` take the same bounded fill and
  stop reloading their registers for every element.

## [blinx2-v0.17.3] - 2026-12-04

### Added
- Mod API v13: `host_image` and `file_read` hooks, so a mod can supply its
  own image for a guest texture and filter a file's bytes as the game
  reads them. Both follow the mod's on/off state, so stock is untouched
  with the mod off, and the read filter runs before the guest sees the
  read complete. The new members are appended, so v11 and v12 mods keep
  their layout. Auto Modellista's JP handling mod uses them for its title
  branding.
- Run-time text at the render scale: a generic host-image hook answers a
  guest texture upload with a high-res image ahead of the texture pack,
  on Metal and D3D11 alike, and its first provider redraws the glyph
  pages a game writes as it runs (Auto Modellista's text) from a glyph
  file built by `xbr enhance glyphs`, keeping each text style's palette
  and falling back to an integer xBR scaler for cells the file lacks.
  Opt-in through `textures.glyphs` (`RECOMP_TEXTURES_GLYPHS`); unset is
  stock.
- Android: the runtime builds and runs as an arm64 APK on the CPU
  renderer (Android 11+), with touch controls, guest RAM on memfd or
  ASharedMemory, one mobile platform layer shared with iOS, and an APK
  built without Gradle. Builds are for owners to make themselves.
- A GPU backend this build lacks (D3D11 on a Mac without DXVK-native, for
  instance) falls back to the CPU rasteriser with one log line instead of
  failing.

### Changed
- The recompiler's `recomp_funcs.h` declares a wrapped function's wrapper
  under the function's own name, so adding or removing a mod hook slot
  recompiles only that function's chunk rather than the whole game. The
  chunk and stub log lines say whether each file was written or
  unchanged.

### Fixed
- Every overlay layer (the menu, toasts, stats) sits inside the window's
  safe area, so an iPhone's Dynamic Island no longer covers the menu in
  landscape. Hosts that report no inset are unchanged.
- On Linux the 4 GB window's fixed mappings are made over the held span
  in one step, closing a race that could lose RAM mirrors.

## [blinx2-v0.17.2] - 2026-12-03

### Added
- The in-game menu's rework: an icon rail and a help pane, sizes from one
  unit grid and a table of type roles, a pad-first focus model (the rail
  previews a section, LT/RT page, Home/End, the right stick scrolls the
  help, Start closes), a modal reset dialog on the Files page, a refreshed
  stock theme with an Atkinson Hyperlegible Bold display face (OFL, beside
  the Regular face), and an opt-in game colour theme with a contrast
  solver behind the new Render "Menu colours" row. Stock stays the
  default.
- On-screen touch controls: a full Xbox pad drawn by the overlay on
  Metal and D3D11 alike, read as player 1 only while no real pad answers.
  The `[touch]` keys are `auto` by default, which is on for iOS and
  Android only, so other hosts are unchanged.
- iPadOS and iPhone builds: the toolkit builds for iOS with a
  title-agnostic entry, an app bundle (`cmake/ios_app.cmake`) with the
  game's XBE icon, pause in the background, a controller notice and a
  first-run screen. Darwin now holds the whole 4 GB guest window, with
  Mach memory-entry mappings where `shm_open` is refused. Builds are for
  owners to make and sign themselves.
- `textures.edits` (`RECOMP_TEXTURES_EDITS`): a small pack of changed
  entries layered over the base texture pack at load, so customising the
  HD pack no longer means repacking all of it.
- Mod API v12: a hook gets the registers its function was entered with
  (`in_eax`, `in_ebx`, `in_esi`, `in_edi`, `in_ebp`), read-only across the
  chain; the struct grows at its end, so v11 mods keep their layout.
- `XBOX_SET_FOLLOWS_ASPECT`: a mod's enable can follow `display.aspect`,
  on when wider than 4:3 and off at 4:3.
- HUD anchor `[[projection]]` and `[[split]]` rows: a screen-space 3D
  model moves with its camera's projection, and a static mesh widens as
  a nine-slice, so Auto Modellista's gauge cluster and menu frame sit at
  the screen edges under Hor+.

### Changed
- The live pad file (scripted runs only) is read once per frame instead
  of every 50 ms, so scripted inputs land on the frame they name.

### Fixed
- A vertex program drawn with lighting, specular and separate specular
  all on gets the fixed-function lit colours in oD0/oD1, as on hardware,
  on both GPU backends.
- Wrapped help text in the menu steps by the normal line height.
- `xbox_MemoryLayoutShutdown` closes the contiguous RAM mapping on POSIX
  too; each init and shutdown cycle leaked a 64 MB mapping and its
  descriptor.
- The overlay font embed reruns when the font list changes, so an
  existing Xcode tree picks up a new face.

## [blinx2-v0.17.1] - 2026-12-02

### Changed
- The new-game template builds with the enhancements layer on and calls
  `xbox_mod_frame` each frame, as the existing games do, so mods that
  need a frame tick run in newly scaffolded games too.

### Fixed
- Shadow volumes that count into destination alpha draw as 3D under Hor+,
  so BLiNX 1's Round 4 (Forgotten City) shadows no longer break into
  panes at wide aspects.
- Function discovery finds the starts the games' seed lists carried
  (EH unwind funclets, field-store dispatch, `call; int3` ends, tail
  jumps, ends past trailing tables), and no longer starts functions on
  switch tables or alignment padding.
- The recompiler removes a stale `recomp_stubs_unresolved.c` when nothing
  is left unresolved. Projects glob `gen/*.c`, so the old stub kept
  compiling and the link failed on a duplicate symbol once discovery
  found the function it stood in for.

## [blinx2-v0.17.0] - 2026-12-01

### Added
- Upstream xboxrecomp v0.18.0, merged. Where both sides fixed the same
  problem the fork's fix stays; upstream's x86-64 MMIO forms, its `+inf`
  w rule and its new defaults (heap split, 64 KB VA alignment) come in.
- Breakdown and Shadow the Hedgehog run on the toolkit: D3D
  InsertCallback delivery, a paced template vblank, CRYCB_TO_RGB colour
  conversion for YUV movies, depth textures with a shadow compare, and
  packed INLINE_ARRAY vertices (Breakdown's captions and HUD).
- Mod API v11: `input_watch` lets a mod react to a port-0 button without
  taking it from the game, and `placement_delta` with `file_watch` edits
  a stage's placements live.
- `RECOMP_NT_VA_ALIGN` sets the alignment of addresses the kernel picks
  in NtAllocateVirtualMemory (default 65536, as upstream).
- Developer tools: `RECOMP_TRACE=skip` names every draw a GPU backend
  skips, `RECOMP_DEBUG=opts_at=<flip>:ao=0|1` toggles AO for scripted
  captures, and `prof_buckets.py --top N` lists the hottest guest
  functions with their x87/MMX/SSE mix.

### Changed
- Under Hor+, full-screen post passes cover the whole wide frame: window
  copies keep the pads, and passes into small unpadded targets squeeze
  the wide frame in (Breakdown's blur and glow).
- Draw merging keeps fixed-function batches under Hor+ and `snap_2d`.
- Frame dumps on D3D11 drop the target's alpha, as Metal's do.
- An opt-in DPC wake of the timer thread without the guest gate; OHCI
  names a dead endpoint and times control transfers.

### Fixed
- JSRF's Dogenzaka load no longer stalls on "Now Loading" when the game
  sets a smaller `RECOMP_NT_VA_ALIGN`: its many page-sized allocations
  fit the heap again.
- Quantum Redshift's lens flares stop flickering: a late visibility test
  settles to its slot's last count.
- The thunk lookbehind stops at the previous import run's terminator, so
  BLiNX 1 no longer has two code words overwritten.
- `MUL`/`MAD` in vertex programs give 0 for x * 0 even when x is inf.
- Perspective and untextured full-frame clear quads reach the frame's
  edges under Hor+ (Shadow's white side bars and edge line).
- Render-target reads span the texture's size, so a stretched glow no
  longer leaves a dark line at the right edge.
- Translucent frame-copy layers no longer count as depth events for
  scene AO, which drew dark rings in Breakdown.

## [blinx2-v0.16.0] - 2026-11-27

### Added
- A native Linux build: the D3D11 backend builds against dxvk-native
  with an SDL3 window, and librashader's D3D11 runtime loads there too,
  so present shaders work on Linux without Proton.
- `present.vsync`: a vsync setting on the menu for every game.
- `audio.volume`: a master volume and an Audio page on the menu.
- Back+L3 and F3 are among the default menu and stats bindings.
- On a Steam Deck the menu warns when a game was started outside Steam.
- The texture pack picker chooses packs by name, and the Pack page shows
  the pack's art and info.
- Pad recording from the overlay: a Recordings page, F1/F2/F5, a
  playback strip, and import, export, rename, delete and Info for each
  recording. Pad chains, setups and `!` actions, a bug-report bundle and
  save re-signing build on it.
- Opt-in scene ambient occlusion before the HUD (`render.ao`, Metal and
  D3D11; off by default).
- SMAA and CAS present shader presets, off by default.
- Texture packs: recolour entries for palettised textures, opt-in
  hex-tile sampling for entries marked `detile`, and a v6 mip blend mark
  for minified 2D chains.
- Developer tools: `RECOMP_TRACE=d3d11_prof` GPU timestamps,
  `RECOMP_DEBUG=host_cpus`, a sampler bucketing tool
  (`tools/prof/prof_buckets.py`), `host_prof`'s `prof_dur`, a per-batch
  cost trace, `RECOMP_TRACE=suspend` and `apu_stream`, PNG frame and
  texture dumps deflated on writer threads, and a store-tracing
  generator option (`recomp --trace-stores`).
- A `[FATAL]` crash line from the env layer on every host.

### Changed
- The run-ahead walker is on by default (depth 64): BLiNX 1 stage 1-3 on
  the Steam Deck goes from 27.6-29.5 to 30 fps at stock, and from 20.8 to
  25.9 enhanced. Deterministic mode keeps the lockstep; `run_ahead=0`
  restores it.
- The occlusion settle waits on the GPU instead of spinning, and the
  checkpoint and semaphore defers while a report is pending are on by
  default.
- Faster pushbuffer execution: merge chains stay open across face flips,
  program and constant uploads decode as one run, indices go through the
  vertex ring, the D3D11 index buffer is bound once, and the walker's
  per-word decode is lighter.
- The overlay menu draws at the display's native pixels, on the SDL
  D3D11 host as well, and keeps the window's shape under gamescope.
- Under Windows and Wine, stdio is buffered and flushed once a flip.
- The build restages present shaders only when they changed.
- NOTICE lists the LGPL components, stb_image_write, the overlay asset
  terms and the patched x86-64 Linux librashader.

### Fixed
- Quantum Redshift's in-race music no longer hiccups: a dry persist
  stream plays the first sound list the title re-arms.
- The recompiler assigns flags at joins it cannot follow instead of
  reading unset flags.
- TEXFILTER's signed channels (bits 28-31) on D3D11 and Metal.
- BLiNX 1's lens flares no longer draw through walls on D3D11 (AO passes
  stay out of an open visibility test).
- Scene AO no longer flickers, including on content drawn after a pass
  at unchanged depth (BLiNX 2's 1-1 pool water).
- A thread another thread suspended now parks at a suspend point, which
  cuts JSRF's CPU pressure on native Linux from 48% to 1.3%.
- The 1 ms host timer period is taken at kernel init for every vblank
  mode, so unpaced titles no longer underrun XAudio2.
- A pad binding held through boot no longer fires on the first poll.
- The menu never loads librashader on the pad thread (JSRF's pad on the
  Steam Deck).
- A pad session closes before it is removed on a signal.
- `render.snap_2d` leaves texture-pack stages as they are with it off.

## [blinx2-v0.15.0] - 2026-11-07

### Added
- Present shaders reach every game: the toolkit stages librashader and
  the `shaders/` presets beside any exe that links the enhancements
  layer, so a game no longer needs its own `xboxrecomp_present_shaders`
  call. Shaders stay off by default.
- The 2D engine (NV062 surfaces, NV09F image blits), copied on the GPU:
  Quantum Redshift's lens raindrops draw from its back-buffer copy
  instead of black, on D3D11 and Metal.
- Texture-shader dot-product modes and real cube maps on D3D11 and
  Metal, so Quantum Redshift's water reflects instead of drawing as a
  flat plane.
- Square-stick mapping (`input.pad_square_left` and `_right`, under
  Controls > Sticks; off by default): a modern pad's round gate reaches
  the full diagonal an original Duke's square gate did. It stretches only
  toward the rim, so drift and partial tilts keep their length, and the
  keyboard's ramped diagonal follows it.
- Mod link settings (descriptor version 2): a mod's page can show a
  toolkit setting as one of its own rows, with one value and one saved
  key. A mod's on/off switch shows the help of its enable setting.
- Texture pack version 3: world entries (`textures.world`), BC1 payloads
  and samplers that follow an entry's own mip chain. `RECOMP_TRACE=tex_mag`
  measures how far each texture is magnified, and `tex_dump` records
  whether a texture was drawn flat, used as a bump source or sampled as a
  render target.
- `recomp` resolves names in the manual file (`--names`), so a port's
  hand-written wraps follow the CLI's per-release names.
- A game can set its own code default for a toolkit key, which the menu
  then treats as the default.
- The mod API reference, a how-to, a template mod with a ctest and the
  order to try hook points in.

### Fixed
- W-buffered depth and polygon offset on D3D11 and Metal: Quantum
  Redshift's billboards, globe clouds and pillars no longer z-fight.
- `RtlTryEnterCriticalSection` shares the Enter/Leave locks, so a title
  that pairs TryEnter with a plain Leave no longer holds the lock for
  good: Quantum Redshift's frontend music and voices play.
- A thread created suspended waits until it is resumed, so a worker can
  no longer run before its creator fills what it waits on (Quantum
  Redshift's Bink setup crashed).
- The menu's Save updates the loaded config, so a later reload keeps the
  saved values.

## [blinx2-v0.14.0] - 2026-11-04

### Added
- `system.language` sets the language the game is told
  (`XC_LANGUAGE`), and the menu's Game page offers the languages the game
  declares. The game reads it at boot, so a change applies at the next
  start; the default stays English.
- Mod API version 8: `draw3d_begin`, `draw3d_tris`, `draw3d_lines` and
  `draw3d_end` let a mod draw world-space triangles and lines over the
  frame at the flip, depth-tested against the game's own depth buffer or
  as x-ray, on D3D11 and Metal. With nothing submitted the flip is
  unchanged. A v7 mod still loads.
- `RECOMP_DEBUG=tex_dump=<dir>` writes each uploaded texture once, by the
  same hash the texture pack loader looks up, so a pack author replaces
  exactly what the game asks for. Off by default.
- The groundwork for restarting a game in its window: a stop probe
  (debug, off by default), a scanner and ctest that classify every
  static, and the guest unwind that brings each guest thread to a known
  stop point. Everything stays off until a game enables it.

### Changed
- The menu sizes to the display it is shown on, not the output height
  alone (`overlay.ui_fit`, default `display`): it is readable on a Steam
  Deck's 7" panel and follows a high-DPI desktop's scale. Its size no
  longer changes with render scale or a shader, the Size setting applies
  at once, and pointer and touch map through the window's fit, so taps
  land at render scale 2 and 3. `output` keeps the old rule.
- Hor+ and `render.snap_2d` no longer stop draw merging: settled 3D
  batches merge as at 4:3, on D3D11 and Metal, so BLiNX 2's stage 2 at
  16:9 no longer slows down.
- Deterministic mode steps its clock only at frame-wait loops, so BLiNX 2
  runs at about 32 flips per virtual second in the mode (8 before).

### Fixed
- On a dump of another release, a hand-written wrap whose address is no
  longer a function start stopped the build at link with an undefined
  `sub_X_gen` and no reason given. `recomp` now stops first, naming each
  address and the likely cause.

## [blinx2-v0.13.0] - 2026-11-03

### Added
- A Saves page in the menu exports a title's saves to a zip and imports
  one back. An import is checked whole (names, sizes, CRCs, title, keys)
  and previewed, the live saves are backed up, and the new ones swap in
  with renames that roll back; the game then quits so it cannot write its
  old saves over them. Export and import wait while the game is saving.
- The Files page imports and exports settings and shader profiles through
  an in-menu file browser (Home, and each drive on Windows). An import is
  previewed before Apply, and keys the menu does not know are kept.
  "Open exports folder" opens the folder in the host's file manager.
- The menu takes the mouse: hover, click, slider drag and wheel steps,
  pad focus regions with button hints, and an on-screen keyboard for
  renames started by mouse or touch. Esc and Backspace act as B. The
  pointer maps through the presented view on Metal and D3D11.
- A new menu layout: compact and expanded sizes (R3), a left toolbar that
  folds to icons, footer buttons with their shortcut glyphs, and
  `overlay.ui_scale` (0.75-2, restart-only).
- Mod API version 7: `glyph_name` and the `{ctl:}` token name a mod's
  controls for the device in use, and a per-mod status panel redraws
  them after a rebind or a device switch. A v6 mod still loads.
- The free camera page draws bindings as glyphs (`{bind:}`), fly controls
  can be held on mouse buttons 1-5, and "Reset <mod> controls" restores a
  mod's bindings without touching its settings.
- Deterministic mode (debug key `deterministic`, off by default): every
  guest clock read goes through one time source that steps once per
  emulated vblank, guest threads take turns in a fixed order, file times
  are fixed, and OHCI pads report on the virtual clock, so a pad replay
  gives the same per-frame state hashes (`state_hash`) run after run on
  one host. With the mode off the clock reads are unchanged.
- `pad_record` can count steps on the title's own pad polls
  (`pad_clock=poll`), ends a record with `@end`, and `pad_quit` closes the
  game once a script has run out.

### Fixed
- Text the CLI packages (`*.sh *.py *.in *.toml *.env *.default *.slang
  *.slangp`) stays LF on Windows checkouts with `core.autocrlf=true`, so
  the build wizard's package step no longer refuses
  `shaders/param-kinds.toml`.
- `pad_record` writes one `@end` when the quit hooks race a poll, a failed
  window close falls back to the quit thread, and the signal path no
  longer formats with `snprintf`.

## [blinx2-v0.12.0] - 2026-11-01

### Added
- The in-game menu marks each row whose value differs from the saved
  config, saves from any page (Save, or Cmd/Ctrl+S) and reverts a row on
  its own. Closing with unsaved changes asks *Exit without saving*,
  *Exit and Save* or *Go Back*. The selected row's help shows in the
  footer, and L3 toggles the hints. A Cmd+S pressed during a rename, a
  capture or the close dialog is dropped, so it never saves a half edit.
- Shader parameters on the Shaders page can be toggles and choices, not
  only sliders, so on/off effects and modes no longer read as a 0..1
  float. The kind comes from the shader's own annotations, with a
  sidecar file for shaders that carry none.
- A mod's captured controls read from one port-0 pad record and can be
  rebound on the Mods page. Ports other than 0 are left to the game, so a
  mod never takes a second player's pad.
- Overlay text can name a pad button or a key by its glyph: Lucide icons
  and Kenney Input Prompts baked into symbol faces (licences in
  `LICENSES/`), key names in the window's keyboard layout, and a
  GameCube family.
- Groundwork for the menu's coming text fields and Files page: a text
  input ring the host window feeds (SDL text input; Win32 `WM_CHAR` with
  DBCS lead bytes) and the menu reads without racing the host thread, and
  a UI-free file browser model for importing and exporting configs that
  never overwrites a file, never follows a planted link and refuses
  names Windows would refuse, on every host.
- HUD tables take a `full` group key: full-width backings (a pause dim, a
  dialogue gradient, a battle zoom) stretch to the wide frame instead of
  staying boxed in 4:3.
- `present.shader_lines` (`"auto"`, `"guest"`, `"host"`) picks whether a
  shader chain gets the guest's line count or the scaled frame; `auto`
  decides by the preset's name or a profile's `lines`.

### Changed
- The HUD layer's stretch moves only the edge still inside the 4:3 band,
  and an already-wide batch counts as full width once it passes one band
  edge. A batch with no triangle list keeps the two-edge rule. With the
  layer on, BLiNX 2's locker-room backdrop now covers the frame, as it
  does with the layer off.

### Fixed
- The shader chain draws into the stock picture's rect instead of over
  the whole window, on Metal and D3D11.
- CRT presets are fed the guest's 480 lines, so at render scale 2 or 3
  their scanline mask no longer beats against the output in wide bands.
  Other presets (`fsr`) still get the scaled frame.
- Hor+: a post pass that reads the padded frame is no longer taken for a
  movie and put back at 4:3, which left a seam and cut the lens flare in
  BLiNX 1.
- The lifter's 8- and 16-bit one-operand `mul`, `imul`, `div` and `idiv`
  read and write AL, AX, AH and DX as the CPU does. They were lifted as
  the 32-bit forms, so `imul cl` wrote the high half into EDX and
  `div r/m8` divided EDX:EAX; BLiNX 1 had a function whose float came out
  as 0 or NaN. Regenerate gen to pick it up.

## [blinx2-v0.11.0] - 2026-10-31

### Added
- Mod API v6: `api->guest_call` runs one of the game's own recompiled
  functions from a mod (inside a hook or frame callback) with every guest
  register, x87 and SSE state saved and put back around it, so the game
  carries on as if no call happened; `api->guest_alloc` gives each mod one
  zeroed block of guest memory, taken at first use so a mod that is off
  leaves the memory map stock. Both refuse host threads. The DPC path now
  shares the same register set and also keeps `g_mxcsr`.
- Shader profiles: named chains of up to 8 slang presets, saved as TOML
  under `config/shader-profiles/`, can be made, named, edited, switched
  and deleted from the in-game Shaders page on Metal and D3D11.
  `present.profile` (`RECOMP_PRESENT_PROFILE`) picks one at start (off by
  default, so stock output is unchanged). A failing stage falls back to
  the stock present with a red row, and a chain forced from the
  environment cannot be edited from the menu.
- Pad scripts and `pad_record` reach games that answer `XInputGetState`
  themselves and never start the USB host (BLiNX 2): `usb_gamepad.h`
  gains `usb_gamepad_game_press`, `_record` and `_pads`, with the same
  step format, so a record replays through either path.
- Recorded pad input can anchor to file opens: `pad_anchor=<text>|...`
  beside `pad_record` writes `@open:<file>` steps, and a replay holds its
  clock to those opens, so a load that runs longer or shorter than when
  it was recorded no longer drifts the presses off the menus. A late open
  is waited for (retrying a recorded tap up to 8 times) and given up
  after 1800 flips. With no key set nothing changes.
- `RECOMP_DEBUG=mod_set_at=<frame>:<key>=<value>,...` makes a menu
  setting change at a given frame, so a live mod switch can be captured
  unattended.

### Changed
- Each game gets its own default hard disk,
  `<data>/xboxrecomp/<title id>`, so titles no longer see each other's
  saves or share one cache. On the first run a game's old save folders
  are copied once from the shared root, which is only read: each copy is
  built in a temporary folder and renamed into place, so a full disk or a
  second instance of the game leaves no half copy, and file times are
  kept. A folder the player has already saved into is never overwritten;
  the log says where the old saves wait to be copied by hand.
  `RECOMP_HDD_DIR` and installed builds are unchanged.

### Fixed
- A start shader profile waits for the shader cache folder on a fresh
  hard disk, reports a missing stage at once instead of waiting forever,
  and its wait is ordered safely between threads.
- A HUD mod's hooks switch together with the HUD anchor layer at the next
  frame, so turning the HUD mod on or off from the menu no longer draws a
  frame with the HUD half moved.

## [blinx2-v0.10.0] - 2026-10-30

### Added
- Mod API v4: a mod declares `needs` and `follows` (the setting it acts
  on), and reports with `api->active()` when it has nothing to do, so a
  default-on mod stays out of the way. Mods can hook recompiled
  functions: `recomp_hook.h` is the contract the CLI's generated hook
  slots call (`[mods] hook_functions` in `game.toml`); hooks run pre in
  order and post in reverse, may skip the original with its stack pop
  and x87 return, and stop at shutdown and while their mod is off. A
  game with no hook slots is unchanged.
- The `[ENHANCE] mods=` token lists the mods at work (`none` at stock),
  so a golden run proves no mod changed it.
- The HUD anchor layer and mod API v5: a game's HUD mod hands over a
  table of the calls that draw each HUD element, and under Hor+ each one
  moves to its anchor (left, right, centre, proportional, stretch) at
  that call and is restored byte for byte after it. Metal and D3D11 lift
  the 4:3 2D clip for the moved batches only while the layer works.
  `display.hud_aspect` (default `display`) and `display.hud_margin`
  (default 0), a *HUD margin* item on the Render page when a table is
  loaded, and `RECOMP_TRACE=hud`. With no table it does nothing.
- HUD mapping capture (`RECOMP_DEBUG=hud_capture=<dir>`,
  `hud_capture_at`, `hud_capture_table`): per-draw HUD candidates in
  `capture.jsonl` and guest-sized frames, for mapping where a game draws
  its HUD; mods see `api->hud_capturing`.

### Changed
- `storage.ram_cache` (`RECOMP_STORAGE_RAM_CACHE`) is on by default: every
  title's cache partition (`Z:`, `Partition3`-`5`) lives in memory, capped
  at the stock 750 MB and never written back, so the host disk no longer
  takes the title's cache churn. `ram_cache = false` or
  `RECOMP_STORAGE_RAM_CACHE=0` (also `false`, `no`, `off`, now read the
  same with and without the enhancements layer) keeps it on disk. The
  `[MEM] exit` line adds `ramcache_mib` and `ramcache_peak_mib` when the
  store was used.
- The MCPX APU DSP is on by default: the GP and EP run each title's own
  DSP56300 programs (reverb, effects sends, the title's mix) on the
  dsp56300 JIT instead of the stub's stereo fold. `XBOXRECOMP_APU_DSP`
  defaults ON on every target with a prebuilt archive (macOS, Linux and
  llvm-mingw Windows, x86-64 and arm64) and OFF, without a warning, on
  the others (MSVC, iPadOS, universal macOS). A tree that cached the old
  default OFF turns ON once at its next configure, and so does an OFF
  given with `-D` under the old toolkit (its cache cannot tell the two
  apart); give `-DXBOXRECOMP_APU_DSP=OFF` again to keep the stub. Unset,
  `RECOMP_APU_DSP` runs the JIT in a build with the DSP and its device;
  `RECOMP_APU_DSP=0`, or a game's `D(APU_DSP, "0")`, keeps the stub.
- Trees that point `XBOXRECOMP_DSP56300_CACHE` at one directory share
  the dsp56300 download: the extraction is renamed into place whole, and
  a tree whose stamp matches is only read. A cached tarball that does not
  match the pin is fetched again, a download that loses the rename to
  another tree with the same file is accepted, and download or extraction
  debris older than an hour is swept. `tests/posix_ctest.sh` fills it
  once per run.
- A texture pack keeps the entries it has read under a 512 MB resident
  budget, oldest freed first, and reads them again on their next upload;
  a pack rebuilt mid-session falls back to the guest's texels.
- Metal decodes a linear read narrower than a dirty render target's pitch
  from guest memory without writing the target back on every flip, as
  D3D11 does (Kingdom Under Fire's front end at render scale 4: about 18
  to 30 fps).

### Fixed
- A window within a pixel of the picture's shape is filled instead of
  letterboxed by one pixel (Kingdom Under Fire sat one row off with a
  dark line at the edge), on D3D11, Metal, the shader viewports and the
  overlay.
- At render scale above 1, flat full-screen draws cover the first host
  row and column (Kingdom Under Fire showed a stale strip); stock scale
  is unchanged.
- The RAM cache drops seeds a title never opened, oldest first, when a
  write needs room past the 750 MB cap, so a stale shared `Cache`
  directory no longer fills it (BLiNX 2's rewind looped on a full disk).

## [blinx2-v0.9.0] - 2026-10-29

### Added
- A Shaders page in the in-game menu: the *Shader* row moves there from
  the Render page, and the active slang preset's `#pragma parameter`s get
  a range row each, applied at the next present on Metal and D3D11, with
  *Reset to preset*. Save writes only the changed values, per preset, as
  `present.shader_params.<preset>.<param>`. The page is left out where no
  shader can run (no chain presenter, or a library that is missing or
  does not load), and the log says why once. `RECOMP_MODS_DESCRIBE=json`
  lists each preset's parameters under `shaders`.
- `LICENSES/` carries the MinGW-w64 runtime and llvm-mingw (Apache-2.0
  with LLVM exception, plus the Legacy NCSA text) notices of the code
  linked into every Windows executable, and `NOTICE` names what each one
  links. The macOS librashader's crate notices
  (`third_party/librashader/THIRDPARTY-macos.txt`, reproducible with
  `notices-macos.sh`) are staged into `shaders/`.

### Changed
- x86-64 Windows uses our D3D11-only build of the unmodified librashader
  v0.12.0 source (`third_party/librashader/build-windows.sh`, llvm-mingw,
  static libc++), pinned by sha256 and fetched from the fork's
  `librashader-v0.12.0-xbr1` release with its MPL-2.0 text and notices.
  It imports only system DLLs, so `present.shader` runs on a stock
  Windows 11 without D3DX9 or the Visual C++ runtime. macOS and arm64
  Windows keep upstream's builds. A load failure names the missing
  import; `librashader_imports` checks the DLL's import table.
- While a shader runs, the present surface is the output size rather
  than the 640x480 frame, so gamescope no longer rescales the mask and
  scanlines by a non-integer factor (colour fringes). Stock output is
  unchanged.
- The bundled `crt-lottes` and `crt-lottes-fast` wrappers set a gentler
  curvature than upstream; the vendored files are untouched.

## [blinx2-v0.8.0] - 2026-10-29

### Added
- `present.shader` (`RECOMP_PRESENT_SHADER`, default `none`, behind
  `XBOXRECOMP_ENHANCE`): the present pass hands the render-scale frame to
  a RetroArch slang preset run by librashader v0.12.0 on Metal and
  D3D11, with a Shader row on the menu's Render page. Bundled presets:
  `crt-lottes`, `crt-lottes-fast`, `crt-hyllian` and `fsr`, or a path to
  your own `.slangp`. The prebuilt library is fetched by cmake, pinned by
  sha256 and loaded at run time, never linked; a missing library logs one
  line and presents as before. The CPU backend ignores it.
- `render.snap_2d` (`RECOMP_RENDER_SNAP_2D`, default off, live from the
  menu): above render scale 1, swizzled and magnified 2D stages sample on
  the guest texel grid, so loading screens and HUD tiles have no seams.
  With it off the shader texts are byte-identical to before.
- `XboxSpinSiteStats` exposes each spin site's pass and yield counts.

### Changed
- Back-to-back triangle batches with the same draw state go to the
  backend as one draw; batches that sample their own colour target are
  never merged. BLiNX 1's snow stages, thousands of tiny batches a frame,
  no longer cost most of the frame. Debug keys `pb_merge` and `pb_mlog`.

### Fixed
- The BUMPENVMAP du/dv decode divides by 128, as the NV2A does, not 127
  (checked against the nxdk_pgraph_tests Bump_map hardware goldens), on
  Metal and D3D11.
- `NtQueryVolumeInformationFile` class 1 and `NtQueryInformationFile`
  class 6 answer on every file backend, so Kingdom Under Fire: Heroes
  passes its fatal screen after character select.
- Under `RECOMP_HEAP_RECLAIM`, free blocks that end at the bump cursor fold
  back into it when an allocation would pass the heap top (KUF's battle
  load).
- The stub boot ROM copies DSP scratch into P memory when a core leaves
  reset, as the MCPX ROM does; KUF's DirectSound check passes and its
  audio is no longer choppy.

## [blinx2-v0.7.0] - 2026-10-28

### Added
- An in-game menu behind `XBOXRECOMP_ENHANCE`, off unless `menu.enabled`
  (`RECOMP_MENU`) is set: Game, Mods, Controls and Debug pages, binding
  capture that refuses an input another action owns, and Save, which
  writes only the changed keys to `config.toml`. `menu.open` defaults to
  F10, Guide+A and paddle1. Its options (aniso, movie, overscan, filter,
  fullscreen, pacing) switch live at the next flip on Metal and D3D11.
  While the menu is open, the game sees released pads.
- The overlay core: a stats strip and toasts on Metal, D3D11 and the SDL
  presenter, armed only when a feature key asks for them. Host actions
  bind keys, pad buttons, paddles and stick directions without passing
  them to the game.
- Mod API v2 (`menu_add`, `on_enable`) and settings API v3: a mod can
  describe its info, typed settings and rebindable controls, and the menu
  gives each mod its own page. `RECOMP_MODS_DESCRIBE` dumps the
  descriptors as JSON.
- Pad setups (`[input.pad]`): remaps, stick swap and inversion, deadzone,
  pad families for glyphs and Steam Input detection, applied in one place
  for every backend. Without `[input.pad]` the pad path is unchanged.
- `storage.ram_cache` (`RECOMP_STORAGE_RAM_CACHE`, off by default): the
  cache partition (`Z:`, `Partition3`-`5`) lives in memory, capped at
  750 MB and never written back, so a title that rewrites its cache all
  the time does not wear the SSD.
- A `[MEM] exit` line on every exit path with the process's RAM and GPU
  memory (Metal, D3D11); the `mem` trace key samples it while running.
- An on-disk cache of compiled D3D11 shader bytecode (`RECOMP_DXBC_CACHE`,
  on by default; `0` turns it off). A warm cache cut JSRF's title load
  gap on the Deck from 1132 ms to 330 ms.
- A USB pad source (`usb_gamepad_set_source`), so a title that reads its
  pads through the OHCI controller (BLiNX 1) gets slots, scripts, rumble
  and hot-plug.
- Opt-in XBE section paging (`RECOMP_XBE_PAGING`): non-preload sections
  load on `XeLoadSection`, as on the console, for titles whose sections do
  not fit in 64 MB at once (BLiNX 1).
- Opt-in features for debugging and benches: the APU DSP on the MIT
  dsp56300 JIT (`XBOXRECOMP_APU_DSP`, `RECOMP_APU_DSP`), the heap
  quarantine for freed guest blocks (`RECOMP_HEAP_QUARANTINE`), the
  event-driven KickOff wait (`kick_event`), the run-ahead walker with the
  PGRAPH notify interrupt (`run_ahead`), guest-priority scheduling under
  the guest lock (`guest_sched`), the in-process sampling profiler
  (`RECOMP_TRACE=prof`), flip-timed pad scripts and the pad recorder
  (`pad_record`).
- x86-64 Linux host groundwork: the toolkit runs natively there.

### Changed
- Merged upstream xboxrecomp v0.15.0 ("Second Reading") and v0.16.0
  ("Small Print"). The fork's host-pad table is now `pad_map`, so
  upstream's `input_map` keeps its name.
- Input bindings use upstream's names (`left_trigger`, `left_thumb`, SDL
  scancode key names). The fork's old names are refused and named in the
  log.
- POSIX hosts link SDL3 (3.2 or newer) instead of SDL2 or sdl2-compat:
  window, input, gamepad hot-plug and audio. SDL2's `SDL_AUDIODRIVER` and
  `SDL_VIDEODRIVER` are still accepted.
- `RECOMP_VBLANK` set to `0` or empty is off, like every other switch.
  Upstream v0.16 reads any set value as its plain tick; other values keep
  that meaning and `paced` is unchanged.
- Contiguous allocations stay off the XBE image's physical pages while
  there is room, as the console's kernel does
  (`RECOMP_CONTIG_AVOID_IMAGE=0` restores the old order).
- On macOS, `present.fullscreen` is a borderless window instead of a
  fullscreen Space.
- Metal and D3D11 keep their texture caches across a `render.scale`
  change, so a change no longer stalls while every texture uploads again.
- Cheaper pushbuffer decode and per-batch setup on D3D11 and Metal: the
  draw time of a heavy BLiNX 2 frame on the Deck went from about 18.5 to
  14.4 ms. Metal's runtime shaders compile as MSL 3.0.
- Host rumble on SDL hosts changes at most once per 100 ms; a stop is
  sent at once.

### Fixed
- Every guest thread has its own non-zero id, and oversized contiguous
  requests are placed top-down, as the console does (Test Drive: Eve of
  Destruction).
- Draws with the depth test off are no longer clipped at the far plane on
  Metal and D3D11.
- Sample data on pages the image names is read from the image, so JSRF's
  music no longer turns into a tone after a `render.scale` change.
- The fence field of register 0x400B10 sits where the title's D3D expects
  it (XDK 5558), so BLiNX 1 passes its first wait-for-idle.
- `KeSetBasePriorityThread` reaches the host thread (SSX 3's crackle on
  native Windows), but only where the host makes a priority exclusive
  (JSRF under Proton).
- APU voices: the frame a voice ends in is mixed, the last sample of a
  buffer plays, and the resampler holds no sample back.
- Late occlusion results amend a settled report (Burnout 3's sun flare
  on D3D11); Metal and D3D11 share one render-target read rule.
- Hor+ seams: perspective screen quads, letterbox band pieces and flat
  near layers.
- A switch arm after a `ret` is never taken for a gap function (SSX 3's
  memcpy).
- Under Proton without raw input, growing the window no longer traps the
  cursor re-centre fallback.
- The POSIX file backend's `O_APPEND` mapping: a `GENERIC_WRITE` handle no
  longer sends positioned writes to end of file.

## [blinx2-v0.6.0] - 2026-10-21

### Added
- Hor+ widescreen for 4:3 titles, opt-in through `display.aspect` (16:9,
  16:10 or 21:9; the default 4:3 is stock): the render target and the
  projection are padded so the 3D view widens, full-width 2D passes
  stretch, the HUD keeps its centred 4:3 layout and `display.movie` places
  movies. Square render targets are padded too, so screen-space
  reflections reach the new edges. Metal and D3D11 match; the CPU
  rasteriser ignores the key.
- `display.overscan = n` crops n guest columns from each side (and the
  matching rows) at present and zooms the rest, as a TV's overscan did.
  0 is stock; it is refused with a wide `display.aspect`.
- A static module table and a versioned mod API (v1) behind
  `XBOXRECOMP_ENHANCE`, so enhancement code such as a game's free camera
  hooks frames, input capture and exit without patching the runtime.
- The fixed-function vertex pipeline: the executor builds the equivalent
  vertex program from the fixed-function state (skinning, lighting,
  texgen, fog, point size) and caches it, so the CPU, Metal and D3D11
  paths all transform those batches. `RECOMP_PB_FF=0` turns it off.
- `RECOMP_AUDIO_THREAD_PRIORITY` raises the APU thread's priority where
  the host allows it; the thread is named `mcpx.apu_thread`.

### Changed
- Under Wine the XAudio2 source queue holds 6 buffers instead of 4, which
  removes the idle underruns on the Steam Deck. Native Windows keeps 4.
- Page-aligned allocations own whole pages and `NtAllocateVirtualMemory`
  reports the rounded size, as NT does; on hosts with pages larger than
  4 KB, guest page protection applies per guest page. The first heap
  exhaustion prints a report of live, slack and free memory.
- The GP stub's mixdown stages bins 6-9 at half and drops bin 10 (the
  reverb send), as the real GP mixes them; titles that do not use those
  bins are bit-identical.

### Fixed
- The sample-limit audio interrupt fires once per sequencer start instead
  of every 2048 samples, so a title's DirectSound service no longer
  restarts the DSPs many times a second (Jet Set Radio Future's first city
  went from 48 to 55.5 fps on macOS).
- ReadFileEx/WriteFileEx completion routines run at the issuing thread's
  next alertable wait, as on hardware, and a manual-reset event set or
  pulsed releases every waiter that started before it on POSIX hosts.
- The colour clear value is read in the colour surface's format when the
  clear runs, so 16-bit targets clear to the right colour.
- Output-buffer scatter-gather entries go to the GP FIFO table instead of
  overwriting the voice table, which cut gaps into streamed audio.
- USB: the new-game template brings up the OHCI model, and a title that
  links its own XAPI gets its pad, with physical addresses resolved as
  XAPI meant them.

## [blinx2-v0.5.1] - 2026-10-17

### Added
- Reproducible builds, opt-in per game through `cmake/reproducible.cmake`:
  file prefix maps for the game, the toolkit, the build tree and the
  llvm-mingw root, no link timestamp and a stable PDB, so the same
  sources and options give the same bytes in any folder. Packagers use
  this to ship patch updates with only the files that changed.

### Fixed
- Texture-shader CLIPPLANE stages now kill pixels on the Metal and D3D11
  backends, as the CPU rasteriser already did; before, user clip planes
  cut nothing on the GPU paths.

## [blinx2-v0.5.0] - 2026-10-17

### Changed
- Merged upstream xboxrecomp v0.14.0 ("Other Machines"): lifter fixes
  (`lock xadd` flags, FCMOV, MXCSR rounding, x87 trig, `in`/`out`, `neg`),
  the APU DSP-ack gate and device-queue stall fallback, arm64 MMIO decoder
  hardening, OHCI split access and upstream's POSIX tests. The fork keeps
  its own pushbuffer executor and Metal/D3D11 backends, its keyboard and
  mouse layer (upstream's Win32-only `RECOMP_MKB` is not carried) and
  `recomp_env` for every knob.
- The disassembler's data-pointer pass from v0.14.0 is fast again:
  probes decode a batch of instructions at a time, share one decode cache
  and memoize tail proofs. Output is byte-identical; BLiNX 2 had gone from
  30 s to more than 35 minutes.
- `xbox_InputGetState` is now `xbox_InputGetPadState` (one host pad, no
  keyboard or mouse) plus `xbox_InputMergeKbm`. A game that maps host
  slots to guest ports itself can read one pad alone; games that read
  slot N as port N are unchanged.

### Added
- `RECOMP_MISSING_FILES` and `RECOMP_MISSING_FILES_LIST`, upstream's names
  for the missing-file report, are accepted as old names of
  `RECOMP_TRACE=missing` and `RECOMP_DEBUG=missing_list`.
- SDL game controller hot-plug (macOS, Linux): a pad connected after
  launch is picked up, and a replugged pad takes its old port back. Ports
  never shift. Windows/XInput is unchanged.
- `RECOMP_FALLOFF_TAIL`: a lifted body that runs off its end into code no
  function claims now dispatches to that address and logs one miss per
  site, instead of returning silently. Under `RECOMP_ABI_CHECK`, short
  esp returns are reported per call site.
- Debug dumps for vertex programs: `vsh_dump` now works on every backend;
  `fb_dump_prog` dumps the flips around the first draw of named programs
  (`fb_dump_prog_before`, `fb_dump_prog_after`); `vsh_const_dump` writes
  each program batch's 192 constant rows (`vsh_const_flips`,
  `vsh_const_prog`). All are off by default.
- New ctests: `pb_clip_border`, `pb_stride0`, `apu_vp`,
  `kernel_file_handles`, `input_hotplug_sdl`, `nv2a_vsh_cdump`,
  `nv2a_fb_ring` and `recomp_env_list`.

### Fixed
- The disassembler refuses a weak function start (a call or tail target,
  an alias) that falls inside an instruction of the body in front of it.
  BLiNX 2 had one such start from a switch table that decoded as a call;
  the cut body returned 4 bytes short on the stack and the game hung at
  the Tom Tom rank exam.
- macOS: a Finder launch starts with a limit of 256 open files, and
  BLiNX 2 keeps 363 cache files open, so it crashed. The runtime raises
  the soft limit at startup, file handles are checked before use (a bad
  or closed handle gives `STATUS_INVALID_HANDLE`, not a crash), and
  running out of descriptors gives `STATUS_TOO_MANY_OPENED_FILES`.
- A vertex attribute with stride 0 is an array whose one element every
  vertex reads, not an absent attribute. SSX 3's rider vanished about a
  minute into a race.
- Colour clears use the clear rectangle alone, clamped to the surface,
  so a clear no longer wipes other parts of the same surface. The CPU
  rasteriser clips at the near plane with the depth test off too. The
  texture border colour (address mode 4) is sampled on D3D11, Metal and
  the CPU rasteriser.
- APU: the voice processor holds the mix while a queued voice is locked,
  as xemu does, so a title's half-updated voice no longer plays as a
  burst. ADPCM decode buffers hold 18 blocks and wider voices are
  refused, so a wide block no longer overruns the stack (upstream #217).
- A title's `E:\CACHE` (`\Device\Harddisk0\Partition1\CACHE`) now goes
  to `<save_dir>/TitleCache` (or under `RECOMP_SAVE_DIR`), not
  `<save_dir>/CACHE`. On Windows, Proton and macOS that was the same folder
  as `Cache`, where Z: and Partition3-5 (the cache partitions behind X:, Y:
  and Z:) go, so the files could mix and collide. Files left in the old
  folder are not moved; the title rebuilds its cache.

## [blinx2-v0.4.0] - 2026-10-15

### Added
- `render.aniso` (`RECOMP_RENDER_ANISO`): anisotropic filtering on
  mipmapped textures: 0 or 1 is stock (off), 2..16 the anisotropy; values
  outside 0..16 are clamped. Read at startup, on Direct3D 11 and Metal.
  The D3D11 side is by [@hgeorgilas](https://github.com/hgeorgilas).
- BUMPENVMAP and BUMPENVMAP_LUMINANCE texture stages on Direct3D 11 and
  Metal. The D3D11 side is by [@hgeorgilas](https://github.com/hgeorgilas).
  `render.aniso` leaves the stock filter on a texture stage that a
  BUMPENVMAP stage reads its offsets from; filtering it anisotropically
  turned BLiNX 2's far sea into noise. The CPU rasteriser still samples
  these modes as plain 2D.
- `RECOMP_TRACE=bump`: one `[BUMP]` line per distinct BUMPENVMAP stage
  setup (stage, input, matrix, scale, offset, formats) on both GPU
  backends.
- `RECOMP_GAME_FILES` (game files directory) and `RECOMP_HDD_DIR`
  (emulated hard disk) are now defined by the toolkit. A game that defined
  them itself must keep its rows under `#ifndef RECOMP_ENV_HAVE_FOLDER_ROWS`.
  The new-game template loads the enhancements layer, sets the window
  title and reads these keys.
- `RECOMP_DEBUG=occ_settle_us=<us>`: the per-frame bound on waiting for
  occlusion results (default 8000); 0 restores the old no-wait path.
- New ctests: `nv2a_bump`, `occ_reports`, `kernel_display_mode`,
  `kernel_path` and `fb_window_wanted`.

### Fixed
- The present size no longer alternates between the back buffers' clip
  sizes. Burnout 3's race-start card switched between 640x480 and 640x464
  every flip, so any scaled present jumped about 20 px. Recently presented
  buffers stay in the size scan, and the present uses the display mode's
  frame, so menus and races present at the same size.
- Visibility (occlusion) reports settle before the title reads them: at
  the end of each pushbuffer walk, before semaphore releases, and at the
  flip, waiting at most 8 ms a frame. Titles that skip draws on a stale
  report no longer drop them (BLiNX 2's characters on the Story Mode menu,
  Burnout 3's race-start flicker).
- `\Device\Harddisk0\Partition1\CACHE` (a title's `E:\CACHE`) resolves
  under the user-data root beside UDATA and TDATA (`RECOMP_SAVE_DIR`),
  not the game files directory, which a title could write into. Path rules
  match only at a path-component boundary.
- Windows: no GDI framebuffer window opens beside the Direct3D 11 backend.

## [blinx2-v0.3.2] - 2026-10-15

### Added
- The new-game template turns vblank and title kevents on, with a fence
  mirror example.
- Texture formats R8B8 (0x29) and LIN_R8B8 (0x16).
- The disassembler warns about call targets in code sections it did not
  sweep.
- The recompiler warns when a function body ends on `leave` / `pop ebp`
  with nothing after it (a likely cut-off function).
- New ctests: `host_nap`, `pb_semaphore` and `pgraph_fence`.

### Fixed
- Semaphore and report offsets are applied relative to the bound context
  DMA object, not as physical addresses, so a title whose fence object is
  not at address 0 no longer hangs in D3D's fence wait.
- With no fence mirror registered, PGRAPH 0x400B10 returns the executor's
  last semaphore release, so such titles no longer spin in D3D's fence
  wait. A registered mirror is never overridden.
- `RECOMP_VBLANK=0` now turns vblank delivery off (unset stays off).
- The disassembler and recompiler decode a code section up to its virtual
  end, not only its file bytes.
- Native Windows: the pushbuffer kick wait spins, then takes a
  high-resolution timer, instead of sleeping a whole timer tick, so busy
  scenes no longer drop frames (BLiNX 2's mission 1-2 city view fell to
  25 fps). `RECOMP_DEBUG=kick_nap=hybrid|timer|delay|spin` overrides the
  mode; Proton and POSIX hosts are unchanged.
