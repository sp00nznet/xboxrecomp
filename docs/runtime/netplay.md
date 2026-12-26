# Netplay (LAN co-op)

Two players on two machines play one game together. Each machine runs the
whole game. Only the pads cross the network (input lockstep), so both
machines must compute the same game from the same pads. A Mac, a Windows
PC and a Linux box can play together.

Code: `src/net/` (the session: wire format, sockets, handshake, lockstep,
desync detection; `net_discover.c`, LAN host discovery) and
`src/enhance/enhance_net.c` (the run's side: start, pad hooks, reports,
the Netplay page). The design is
`openspec/changes/coop-p1-lockstep/` in the BLiNX 2 repository.

## Starting a session

A session starts with the run. It never starts in the middle of a game.

| Host | Joiner |
|---|---|
| `RECOMP_NET=host` | `RECOMP_NET=join:192.0.2.20` |
| or `net.mode = "host"` | or `net.mode = "join"` and `net.peer = "192.0.2.20"` |

- The host listens on UDP port 47960 (`net.port`, or `host:<port>`).
- The joiner names the host's address. It can add a port:
  `join:192.0.2.20:5000`, `join:[fe80::1]:5000`.
- The host waits 300 s for a player, and a joiner waits 60 s for the host
  (`net.timeout`; 0 waits until the window closes). After that the run goes
  on alone.

From the game, open the menu's Netplay page:

1. Pick **Play as**: host or join.
2. A joiner types the host's address in **Host address** (with the
   keyboard, or the on-screen keyboard on a pad).
3. Set the **Input delay**, then press **Host** or **Join**.

### Finding a host on the network

**Find games on this network** (`net.discover`) is on by default, an
exception to the rule that enhancements are opt-in. While the Netplay page
is open it lists, under **Games on this network**, the games on the same
network that wait for a player (openspec `net-lan-discovery` in the BLiNX 2
repository). Each row shows the host's name (`net.name`, by default the
computer's name) and its address. Press one to join it: the same as typing
its address and pressing Join, except that `net.peer` keeps the address
you typed (a friend's on another network). A host whose game or build
differs from yours is shown greyed with the reason
("another build: host 1a2b3c, you 4d5e6f"); settings and mods are still
compared at the handshake, which names the first that differs. Typing an
address still works, for a host on another network or with discovery off.
Pressing Host or Join keeps the toggle as it is on the page, saved or not,
for the session and the next launch, as it keeps Play as and Input delay.

- On by default does not mean a socket in normal play. A host answers
  only while it waits for a player, and stops as soon as a player joins;
  the page probes only while it is open. A run with no session that
  never opens the Netplay page (goldens included) opens no discovery
  socket.
- A host answers only probes from LAN addresses: private (10/8,
  172.16/12, 192.168/16), link-local (169.254/16), loopback and CGNAT
  (100.64/10). Other sources get no reply, so a host with a public
  address or a forwarded port does not tell the internet its name and
  build.
- The page sends a probe about once a second: an IPv4 broadcast to
  255.255.255.255, to each network interface's own broadcast address, and
  to 127.0.0.1 (a second game on the same machine). A host that stops
  answering leaves the list after 3.5 s.
- Discovery uses UDP port 47961 on the host, whatever its `net.port`. A
  firewall that lets the game host (UDP 47960) by program lets this
  through too; one that opens ports by number needs 47961 as well.
- A host whose `net.port` is 47961 does not answer: the discovery socket
  shares its port, so the session's own socket could not bind it. Hosting
  works and the log says why it is not found; the joiner types the
  address. For two hosts on one machine, give the second another port
  (47962). A second game hosting on 47961 while another game on the
  machine waits for a player cannot bind either, for the same reason.
- Only replies to the page's last few probes count (they carry its
  nonce), so a datagram nobody asked for lists nothing.
- `net.discover = false` turns both sides off.
- Scripted session runs (test harnesses, A/B pairs) set
  `RECOMP_NET_DISCOVER=0`: a waiting host would otherwise answer any
  game browsing on the LAN, and a page left open would probe it.

The game saves these settings (`net.role`, `net.peer`, `net.delay`) and
restarts itself straight into the session: the same program, arguments and
folder, on macOS (the `.app` too), Windows and Linux. When the session
ends (Leave, the partner leaves, the link is lost, a desync after its
report, or the handshake fails), a session started this way restarts the
game again into normal play. That restart clears the `RECOMP_NET_DELAY`
and `RECOMP_NET_DISCOVER` the session's restart set, so normal play reads
both from the config again. It unsets them even when they came from the
environment the game was first launched with, so a launch-time
`RECOMP_NET_DELAY` or `RECOMP_NET_DISCOVER` lasts only until the first
session ends; set the config key to keep it. A session started with `RECOMP_NET` or
`net.mode` does not restart: the run goes on alone, as before.

## What a session does

- **The det profile**: a session sets `deterministic`, `portable_fp`,
  `occ_bool` and `det_pace=net`, and turns `run_ahead` off. You set no
  DEBUG keys yourself. If `occ_bool=0` is set, the session refuses.
- **The handshake**: it runs before any game code, at the end of the path
  setup. Both sides compare these things:
  - the toolkit commit and the game commit the exe was built from;
  - the XBE's hash, the title id and the RAM size;
  - the det keys (`det.occ_fixed` included, and `det.pipe`: whether the pipelined walk runs, on Metal or D3D11 only, since a backend write-back lands a grant later under it);
  - the settings that reach game state: `sim.*` keys, which always must
    match (`input.pad_square_left`, `fps.mode`, `system.language`), and
    `render.*` keys, which must match because they may reach game state
    (`display.aspect`, `display.hud_aspect`, `display.hud_margin`), unless
    the game lets each player keep their own (`RECOMP_NET_OWN_ASPECT`, see
    below);
  - `render.scale`, unless the game lets each player keep their own
    (`RECOMP_NET_OWN_SCALE`, see below);
  - `render.backend_class`: `gpu` (Metal, D3D11, GLES) or `cpu` (the CPU
    rasteriser, and a headless run). The two do not compute the same game
    state, so a GPU game and a CPU game refuse each other with a message
    that says so;
  - the render-only memory ranges mods left out of the state hash
    (`state_exclude`, mod API v18);
  - every mod: whether it is on, its version and each of its settings.

  The OS may differ between the two machines. Anything else that differs
  refuses the session, and the message names the key on each side. Make the
  settings equal, then start again.
- **Saves**: the host packs its saves for the title (UDATA and TDATA, at
  most 16 MB) and sends them. Then both machines move to a scratch disk,
  `<hdd root>/netplay/hdd` (or `net.dir`), that holds only those saves.
  Your own saves are never written. The scratch disk is emptied at each
  session start. A folder that does not hold the `.xbr-netplay` marker is
  never emptied.
- **Saves at the end**: when a session ends cleanly (you leave, or the
  partner leaves), the host's own saves take the session's progress. First
  the old saves are zipped to `<hdd root>/netplay-backups/saves-<date>-<time>.zip`
  (the newest 3 are kept), then the session's saves replace them. The game
  is held at its next pad read while they are copied, so no save is torn.
  Closing the window is a clean end too: the game waits up to 10 s for the
  copy before it closes. A desync or a lost link does not copy anything:
  the session's saves stay on the scratch disk (for the report), and the
  end note and the log say so. The joiner's own saves are never changed.
- **Nothing is lost**: if a host session ended without its copy (a lost
  link, a desync, a crash, a copy that failed), the next session zips its
  saves to `<hdd root>/netplay-backups/session-<date>-<time>.zip` (the
  newest 3 kept) before it empties the scratch disk.
- **Starting from the page** is refused with "saving, try again" while the
  game writes a save. The restart shuts the game down only once it knows
  it can start the new one; if it cannot, the game goes on with a note.
  On Windows the new game starts while the old one shuts down, and waits
  for the old one to end (15 s at most) before it reads its config or
  opens the port. With `RECOMP_STDIO_LOG` set, the new game logs to the
  other of `<log>` and `<log>.relaunch.log`, so neither game cuts the
  other's log short.
- **While the copy runs** the game is held, but its window still answers:
  it stays responsive, and the end note draws.
- **Who may join**: the host answers any address that says hello, each with
  its own random session id (from the system's secure random source), and
  takes as its partner only an address that answers back with the id sent
  to that address. A third machine cannot pin another address with the id
  it was sent. Once a partner is pinned, packets from any other address
  are dropped.
- **Players**: the host is player 1 and the joiner is player 2. Each machine
  sends what its own first pad does. Every other port is unplugged on both
  machines, because a pad that only one machine had would make the two
  games differ.
- **Input delay**: a press takes effect `net.delay` pad reads later on both
  machines (default 2, which is 67 ms at 30 fps; range 1-8; the host's value
  counts). With `net.delay_auto` (on by default, the host's value counts)
  each machine sizes the delay of its own presses from the round trip and
  the jitter both sides see: it rises within a second when the link gets
  worse and comes back down after ten calm seconds, never under
  `net.delay` and never over 6 (or `net.delay` when that is higher). The two machines may then use different
  delays; each press is still sent for the pad read it belongs to, so both
  games get the same pads. When the partner's pads are late, the game
  waits. After 250 ms the note "waiting for the partner" shows.
- **Pacing** (openspec coop-pacing): each machine measures how early the
  partner's pads reach it and sends that along. The machine that is ahead
  (whose partner's pads only just make it) runs a little slower, and the
  other a little faster, until both have the same headroom; a machine that
  stays slower (a GPU at its limit) is matched by the faster one, evenly,
  up to 25% slower, instead of the faster one waiting at every other pad
  read. A wait costs its time once: the machine that waited does not race
  to catch up with the clock afterwards. A machine that falls behind on
  its own (a heavy frame) still catches up, as it would alone.
  Guest state never depends on it, only when the host runs each frame.
- **Sound in a session**: the sound plays at the game's pace with its
  pitch kept: a time stretch (WSOLA, as SoundTouch) follows the speed the
  game makes sound at, so beside a partner that holds 70% of the speed the
  music plays at 70% tempo, not 30% short. At full speed it is the sound
  sample for sample. The queue stays about 48 ms deep (plus the stretch's
  30 ms); on a machine whose frames bunch it grows (to 128 ms at most)
  after each time it ran dry, and shrinks back in calm. After a stall (a
  load, a wait for the partner) the game catches up faster than real
  time: past 150 ms over that depth the extra is cut, faded out and back
  in, so the sound never trails the game by more. When the game waits
  longer than the queue, the last moment of sound plays on and fades out,
  and the sound fades back in when the game goes on: no clicks.
  `RECOMP_DEBUG=audio_stretch=0` steers the playback rate instead (5%,
  which moves the pitch), for comparison.
- **Hitches**: the D3D11 shader cache stays on your own disk during a
  session (the scratch disk is emptied each time), so a shader is compiled
  once, not every session. On a Mac with AirDrop/Handoff on, the log says
  that Wi-Fi may pause for about 80 ms every second or two; a cable or
  AirDrop off avoids it.
- **Pacing numbers**: every minute and at the end each machine logs a
  `[NETPACE]` line (pad-read intervals p50/p95/p99/max, waits, stalls over
  50/100/250 ms, the headroom on both sides, the delay, the rate and the
  audio counters). `RECOMP_TRACE=net_pace` adds one line per pad read.
- **Pause**: "Pause or resume" holds both games. The partner sees a note.
- **Own full-screen view** (`net.own_view`, off by default): in the game's
  split screen, the window shows only this machine's player, with that
  player's HUD moved to the window's edges. A top/bottom split or quarters
  fill the window at its aspect; a left/right split keeps the view's
  height, so its narrow view sits in the middle with black at the sides. It is render-only: the game still draws its split frame as before,
  and the backend draws the local view a second time below it, in render
  targets made twice as tall, for the window alone. The game, its cameras
  and its visibility tests are untouched, so it is not in the handshake and
  each player picks for themselves. The view is found from the clips the
  game draws with (quarters, then halves, top/bottom before left/right);
  host is the first view, joiner the second. Metal and D3D11 only; it
  needs a restart, and `render.ao` stays off with it.

## Desyncs

Every 30 pad reads, both machines hash the guest RAM, spread over the
window, and compare the hashes. An occlusion query that has to guess after
2 s also counts as a desync. On a desync:

- the session ends, as when the partner leaves: each game plays on alone
  with its own state (the partner's port unplugged), the session's saves
  are not copied, and a note says so. The menu's Netplay page shows the
  game as out of step and offers Quit the game. A session started from the
  launch page plays on alone for 20 s, then goes back to normal play. With
  `RECOMP_DEBUG=net_desync_exit` the game exits with code 3 once the report
  is written instead (for harnesses);
- each machine writes a report under `<net dir>/reports/desync-<session>-<role>/`:
  - `report.txt`: the reason, the first window that differs, the 64 KB
    pages that differ (with both hashes), and both machines' handshake
    texts;
  - `inputs.pad`: both pads for the whole session, as a pad script on the
    poll clock;
  - `saves.zip`: the saves the session started from;
  - `page-<address>.bin`: this machine's bytes of each page that differs
    (up to 8), to compare byte for byte with the partner's report. The
    game waits (up to 4 s) at its first poll after the freeze until they
    are written, so they show the state near the window that differed, not
    after solo play moved on.

  With these files the session can be replayed on one machine. The report
  stays on the machine; nothing is sent anywhere.
- To test the detection, `RECOMP_DEBUG=net_desync_at=<poll>` flips one byte
  of guest RAM on one peer at that poll.

The session does not resync after a desync yet (planned for P2), so a
desync ends the session.

## The connection line

While a session runs, a line in the stats strip's corner (top right) shows
how the link is doing:

    co-op · 34 ms · delay 2 · stall 3%

- the round trip (`-- ms` until the first one is measured, and while
  nothing has come from the partner for a second),
- the input delay in pad reads,
- the share of the last two seconds the game spent waiting for the
  partner's input (a pause is not counted).

A dot before it gives the quality. Green: fine. Yellow: the round trip
wants a larger delay than the session has (from 68 ms at delay 2; with the
adaptive delay only once it is at its cap of 6), the game
waited 5% of the time, a read waited past 250 ms, or the round trip is
over 120 ms. Red: 20% waiting, two long waits, a 250 ms round trip, or a
second with nothing from the partner. Red text: the link silent for 5 s, a
desync, a failed start, or the end of a lost link. A
clean end shows for 10 s, then the line goes.

With the stats strip on (`overlay.stats`, F3) the line sits under it;
with the strip off it takes its place. `overlay.net_stats = false` (or the
Netplay page's Connection strip toggle) hides it. It only reads the
session's counters, so showing it changes nothing in either game.

## Disconnects

- After 5 s with no packet, a note says the connection is lost.
- After 20 s the session ends. The partner's port is unplugged, and you play
  on alone on the session's saves (a page-started session restarts into
  normal play instead).
- Leaving from the page, closing the window, or stopping the game with
  SIGTERM or SIGINT (Ctrl-C) tells the partner at once.

## Each player's own render scale

A game whose scale readers are audited sets `RECOMP_NET_OWN_SCALE=1` as a
game default (BLiNX 2 does). Then each player keeps their own
`render.scale`:

- **The info lines.** The handshake sends `~render.scale` (as asked) and
  `~render.scale_drawn` (after the device fit) as informational lines,
  which it shows but does not compare. A game without the opt-in compares
  `render.scale`, so a pair where only one side opts in refuses.
- **The session's scale.** Both peers follow the larger asked scale, at
  most 8 (`net_info_sim_scale`). A mod that turns the scale into guest
  state must read `enhance_net_sim_scale()` (enhance_net.h), never
  `nv2a_host_render_scale()`: outside a session they are the same, in a
  session it is the same on both peers. BLiNX 2's detail table does this.
- **Visibility.** Counted at the host pixel, two GPUs at different
  resolutions disagree on a few visibility tests (a sliver of the sun past
  an edge). occ_grid (on by default) counts every test at guest
  resolution instead: above 1x each batch on a whole-scaled target is
  placed with guest pixel centres on host pixel centres (half a host pixel
  on at even scales, the reads moved with it so each pass reads the texels
  it read before), and a test's bounding draw counts only those pixels.
  Each side sends `~det.occ_grid` (1 when it is on and its grid shader
  built; shown, not compared). When both send 1 and the aspects match, a
  pair at different scales keeps the GPU's answer, and flares hide as at
  1x. When the scales differ (asked or drawn, or either side draws below
  what it asked) and either side sends 0, every result is fixed visible on
  both (`net_info_scales_mixed`, `net_occ`): written at GET_REPORT, with no
  GPU query, as `zpass_fixed` does. Flares then show through walls, and the
  connect toast says so.
- **Locked in a session.** While a session runs, the menu shows
  `render.scale`, the compared keys and every mod row (switch and settings)
  as locked: "Can't change during an online session". A scale request from
  any other path is refused with a line. Players pick their own before
  they connect.
- **A refit ends the session.** If the device fit lowers the drawn scale
  during the session (the frame grew past the GPU's texture limit), the
  session ends as a desync and says why. The other GPU may then answer
  differently, and Metal and GLES write the old targets back into guest
  memory. The one exception is a change before the first frame while the
  fixed rule is on: nothing of it reaches the guest.

## Each player's own aspect and HUD

A game whose aspect readers are audited sets `RECOMP_NET_OWN_ASPECT=1` as
a game default (BLiNX 2 does). Then each player keeps their own
`display.aspect`, `display.hud_aspect` and `display.hud_margin`:

- **The info lines.** They go as `~` lines, shown and not compared, and
  `render.own_aspect=1` is compared, so a pair where only one side opts in
  refuses.
- **The session's aspect.** Whatever of the aspect reaches guest state
  (wide-screen culling planes, a detail restore) must read
  `enhance_net_sim_aspect()`: the wider of the two players' aspects (a
  tie: the smaller numbers), the same on both, at most 21:9
  (`net_info_sim_aspect`). A player wider than that prepares less than
  their picture shows: some pop-in at the edges, never a desync.
  The narrower player's game prepares a little past its picture. Widening
  only on the draw path is not enough: a draw path stores levels, node
  matrices and frame stamps the game reads back (measured in BLiNX 2).
- **Declared memory.** Memory that only the player's own aspect or HUD
  keys fill and that only the GPU reads (BLiNX 2's two sprite queues,
  which hold the vertices the HUD layer moved) is declared with
  `enhance_net_exclude_aspect()` before the session. It is left out of the
  state hash only in a session where the two players' aspects or HUD keys
  differ, whatever mods are on.
- **Visibility.** Aspects that differ as ratios are two pictures, so they
  set the fixed visible results, occ_grid or not: a rule that does not
  depend on the scale does not change that, as the wider picture sees a
  flare in its side pads that the narrower one clips.
- For A/B runs, `RECOMP_DEBUG=own_aspect_ab=W:H` runs a single player as
  in such a session at aspect W:H.

For tests, `RECOMP_DEBUG=occ_fixed=visible|hidden|off|shadow` forces a
rule, `off` keeping the GPU's answer even with mixed scales and `shadow`
writing visible while the GPU still counts (for A/B logs), and it is
compared at the handshake. `occ_grid=0` turns occ_grid off (then sent as
`~det.occ_grid=0`). `occ_log=<path>` writes one line per result: vblank,
address, the count measured, the count written.

## Mods

A mod keeps two games in step when it declares `XBOX_MOD_LOCKSTEP_SAFE`
(mod API v18). The flag means that the mod changes guest state only from
its settings and from guest state. It never uses local input, host time or
host files. A mod that only draws (an overlay or a status card) and never
touches the guest is safe.

A run that asks for a session (the Netplay page's relaunch, `RECOMP_NET`,
or `net.mode` for scripts) holds every mod without the flag off, for that
process only (openspec `net-mods-off`):

- The mod is never inited, so a mod that cannot switch off live is
  covered as well.
- The config is never written. The relaunch back into normal play runs
  the mods as the config has them.
- The log says `[NET] switched off for the session: <mods>` and a toast
  names them, for the mods whose switch was on.
- On the Mods page those mods read Off, and their switch and settings are
  locked with the reason "Off for the online session (not co-op safe)".
- The handshake sends them as `~mod.<id>=off for the session` lines,
  which it does not compare, so their settings never refuse a session.

The settings of the mods that run are compared at the handshake. The
game's hidden glue (`XBOX_MOD_HIDDEN`) runs whatever its key says, so a
hidden mod without the flag still refuses the session, named.

## Keys

| Key | Env | Default | |
|---|---|---|---|
| `net.mode` | `RECOMP_NET_MODE` | `off` | `off`, `host`, `join` at every start (scripts); `RECOMP_NET` wins |
| `net.role` | | `host` | the Netplay page's pick (the page writes it; starts nothing by itself) |
| `net.peer` | `RECOMP_NET_PEER` | | the host's address, for join |
| `net.port` | `RECOMP_NET_PORT` | 47960 | the host's UDP port |
| `net.delay` | `RECOMP_NET_DELAY` | 2 | input delay in pad reads, 1-8 (the host's counts); the floor with `net.delay_auto` |
| `net.delay_auto` | `RECOMP_NET_DELAY_AUTO` | `true` | each machine sizes its own delay from the link (the host's counts) |
| `net.dir` | `RECOMP_NET_DIR` | `<hdd root>/netplay` | the scratch disk and the reports |
| `net.timeout` | `RECOMP_NET_TIMEOUT` | 300 host, 60 join | seconds to wait for the partner |
| `net.discover` | `RECOMP_NET_DISCOVER` | `true` | LAN discovery: a waiting host answers on UDP 47961, the Netplay page lists hosts |
| `net.name` | `RECOMP_NET_NAME` | the computer's name | the name a waiting host shows to others (LAN discovery) |
| `overlay.net_stats` | `RECOMP_OVERLAY_NET_STATS` | `true` | the connection line in the stats corner while a session runs |
| `net.own_view` | `RECOMP_NET_OWN_VIEW` | false | the own full-screen view in split screen (this machine only) |
| | `RECOMP_NET_OWN_SCALE` | game default | 1: each player keeps their own `render.scale` (above) |
| | `RECOMP_NET_OWN_ASPECT` | game default | 1: each player keeps their own aspect and HUD keys (above) |
| | `RECOMP_NET_RELAUNCH` | | set by the page's restart; the session's end restarts into normal play |
| | `RECOMP_NET_RELAUNCH_PARENT` | | set by a Windows restart: the new game waits (15 s at most) for the old one to end before it takes the port |

## Known limits

- A desync ends the session (no resync until P2).
- iOS and Android cannot restart the game themselves: the page says so.

## For later: each player's own view

The aim is that each player keeps their own render scale and aspect, with
a full-screen view of their own character. The scale is done (above). The
plan for the rest, in BLiNX 2's `openspec/changes/coop-indep-settings`:

- **A2:** the host's visibility results applied on both peers at a fixed
  lag, so flares hide again with mixed scales. Parked: occ_grid gives the
  same with equal aspects; A2 would still cover mixed aspects.
- **B:** the aspect and HUD keys, through `state_exclude` (mod API v18)
  for render-only guest memory, and widening on the draw path instead of
  in the guest's view planes.
