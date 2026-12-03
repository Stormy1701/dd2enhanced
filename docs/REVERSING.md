# Destruction Derby 2 (NTSC-U, SCUS-94350) — reverse-engineering notes

Addresses are KSEG0 virtual addresses in the retail executable
(`SCUS_943.50`, SHA-1 `9b035bad63d7d4ec16e808fd3f470316eea0d2f5`).

## Disc layout

| Item | Notes |
|---|---|
| Track 1 | MODE2/2352 data: `SYSTEM.CNF`, `SCUS_943.50`, `DIRINFO`, `INTRO.STR`, `XTRO.STR`, `XTRO.XA` |
| Tracks 2–19 | CD-DA music (also listed in ISO as `DD2_MUS/TRACKnn.SWP`) |
| `DIRINFO` | 110-entry archive. Record = `char name[16]; u32 loc; u32 size`. `loc >> 16` = sector offset inside DIRINFO |

## Code modules

| Module | Load address | Notes |
|---|---|---|
| `SCUS_943.50` | `0x80010000`–`0x8007A000` | entry `0x800696E8`, gp `0x80079124` |
| `FRONTEND.BIN` | `0x801C4000` | menus; header tag `ZZZZPAD1` |
| `RESULTS.BIN` | `0x801C4000` | results screens; tag `REDCROSS`; swaps with FRONTEND |
| `GENERAL.BIN` | `0x801E0000` | resident in-race code |
| `NTSCINTR.EXE` / `NTSCXTRO.EXE` | `0x80100000` | FMV players, started with BIOS `Exec`; differ only in the stream name and one frame-count immediate at `+0x1AA4` |

Overlay bases were solved by matching `jal` targets to function prologues.

## Engine facts

* Pads: BIOS pad driver (`InitPad` buffers at `0x800A1C94`, 34 bytes each).
  Pad reader `0x80050470` accepts ID `0x2000` (NeGcon, `0x23`) and `0x4000`
  (digital, `0x41`) via `(halfword0 & 0xF0FF)`; expected IDs at gp+2000.
  NeGcon bytes: [4] twist, [5] I, [6] II, [7] L.
* Heap: BIOS `malloc`. Boot `InitHeap(0x800A8E30, 0x74F1CC)`; per-mode
  `InitHeap(0x800AC000, 0xE0000)`. Primitive double buffers sized per mode by
  `0x8005B2F8(size)` (race: 2 x 256 KB).
* Asset loader `0x80051E98`: descriptor word +4 = `size << 8 | type << 3`;
  per-type handlers at `0x800717C0`; result is `realloc`ed to the returned size.
* Object visibility `0x80024FBC`: GTE MVMVA to view space, then
  near/far test against `0x800798D0` / `0x800798D4` (far = 32768 by default)
  and side planes. Visible objects build a cached model via `0x8005D370`
  (malloc); hidden ones are evicted by `0x8005AF24`.
* Frustum side planes are computed in the function containing `0x8004F100`
  with libgte `SquareRoot0` (`0x80062E50`):
  `0x80079A9C/0x80079AA0` (horizontal), `0x80079ABA/0x80079ABC` (vertical).
* libetc VSync wait helper `0x8006964C`: iteration-count timeout, so CPU
  cycle accounting must be realistic (RAM loads ~5 cycles).
* libcd interrupt reader `0x8005EE30` dispatches through a 5-entry table at
  `0x80010F38`.

* Track zones (race tracks, track type `0x80079BE4` < 8): the track's
  scenery is split into zones (28 on Pine Hills), each LZ-compressed in RAM.
  `*(*(0x80079A50))` is the zone table: `u32 offset[n]` (offset[0] = 4n),
  zone source = table + offset. Decompressed zone = `s32 count` + `count`
  records of `u32 model_offset; u32 x, y, z` (position in the high bits,
  rounded to 32768, + 0x4000; centre offset in the low 15 bits - 0x4000;
  model byte +4 bit 7 = absolute position, no offset). Max 32 objects.
* The game streams at most 14 zones into slots: zone id per slot
  `0x8008011C` (s32, -1 free, -2 unload, -3 loading), buffer pointers
  `0x80080064` (14 x malloc(0x4000) at `0x80024C60`), object counts
  `0x80090C74`, objects `0x8009B8DC` (28 bytes each, 32 per slot),
  positions `0x800A722C` (16 bytes), centres `0x800A5910` (8 bytes).
  Which zones are wanted comes from the current track node's neighbour list
  (`*(0x80079AF8)`, bytes +32/+34). Decompression is incremental, 1KB per
  frame, through the stream at `0x800942B8` (`src, dst, remaining,
  u16 budget, s16 state` - state -1 when done) and `0x80050BA0`.
* Zone functions: `0x80025454` parse zone (buf, slot), `0x80025314` draw
  all slots, `0x80025908` per-frame streaming, `0x80025840` unload slot,
  `0x80025CC8` initial load, `0x80026098` race-start setup (arenas, type
  >= 8, load uncompressed zones until one has < 32 objects),
  `0x80026164` unload all.
* Scenery object draw: `0x8004F5EC(0, pos)` sets the translation, then
  `0x80024FBC(obj, centre)` transforms the centre (MVMVA), tests view depth
  against near/far (`0x800798D0/D4`) with the model's radius (`u16` at
  model+0) and the side planes, chooses LOD (switch distance at model+6) and
  draws via `0x8005B0A0`/`0x8005AFB4` (mesh dispatch tables `0x80072044` /
  `0x800720F4`, per-primitive renderers such as `0x80055258`, `0x80055440`).
  Cars and other moving objects use `0x80024E90(obj)`, with the view
  position left at `0x80089304` by the caller.
* Per-polygon renderers drop a polygon when the GTE FLAG after RTPT/RTPS
  has any bit of the mask at gp+2092 (`0x01C66000`: SX2/SY2, DIV, SZ, IR1-3
  saturation) and index the ordering table with the raw OTZ (no clamp). The
  IR3 saturation at 32767 is the real draw distance of every polygon.
* Display lists: one linked-list GPU DMA per frame. The race HUD is linked
  at the front-most ordering-table entry, after every 3D primitive (packets
  in the static area around `0x8007A000`); position markers, smoke and sparks
  are 2D sprites sorted among the 3D primitives.
* Track unlocks: `0x80079758` = race tracks open (s32, starts 4, max 7),
  `0x8007975C` = bonus tracks open (starts 1, max 4). Raised on division
  promotion (`0x8004A8EC`: max(n, div+5) / max(n, div+2)), saved/restored
  by the memory card code in `GENERAL.BIN` (`0x801E7808`, `0x801E7D40`).
  Name-entry cheats in `FRONTEND.BIN` (`0x801CE590`..): `CREDITZ!`,
  `MACSrPOO` (sets 7 / 4), `ToNyPaRk`. `dev.unlock_all_tracks` /
  `--unlock-tracks` enforce 7 / 4 every vblank (`hooks_vblank`).

## Cars, AI, pits and saves

* Cars: 20 structs of 436 bytes at `0x8008A254` (car 0 = player 1).
  +0x30/+0x38 world position, +0x78 |speed| (HUD mph = speed * 1843 / 4096,
  stored at `0x8009568C`), +0x7C signed speed, +0x84 steering, +0x88 throttle
  (+32768 accelerate, -32768 brake / reverse; physics drive force =
  throttle * +0x12C / 4096), +0x90 tyre grip limit (per-slot table
  `0x8006F990` at race start), +0xF0..+0x118 damage per zone.
  Per-car race records (20 bytes) from `0x8009568C`; lap at +12.
* Race type `0x80079744`: 0 practice, 4 championship (saved with the game).
* Front-end overlay at `0x801C4000`: FRONTEND.BIN starts "ZZZZPAD1", RESULTS.BIN
  "REDCROSS"; in a race it holds other data. GENERAL.BIN ("ZZZZPAD4") stays at
  `0x801E0000`. The race-end zone unload (`0x80026164`) runs only when the
  next race loads, so the overlay tag is the reliable "not racing" test.
* Player input: `0x8003CAC8(player)` -> `0x80045928` maps the logical pad
  (`0x8008C480`) to the car and writes +0x88 every frame. Throttle and brake
  are buttons: the pad reader `0x80050470` turns a NeGcon's I / II into the
  Cross / Square bits at >= 128 (L into 0x0400 above 0x7F00); only the twist
  stays analogue (`0x8008C488`). NeGcon A / B land on the Circle / Triangle
  bits, so menus select with I and go back with B.
* Computer drivers: `0x80026750(car)`, called for cars 1..19 (all cars in
  attract mode), runs a per-car script (+0x168) that sets +0x88, +0x194, ...
  Physics: `0x8003CAE8` / `0x8003DDD0`.
* Car models: two objects per car at `0x8007EE38 + car * 56` (far model, then
  the full-detail one 28 bytes later); `0x8001D234` draws the full one only
  when the view depth is < 5000 (and only then updates its damage dents).
  Not so for the player (car 0): its first object is the player's own full
  model (`0x801C7EE8` in a Pine Hills practice, own body and paint), the second the
  shared opponent model, so the full-detail swap must skip it (it only swaps
  a far model shared by 3+ cars).
* Pit stop: track-node events per car (handler table `0x80070F84` by node
  type): type 3 sets "in pit zone" `0x8007970C`, type 4 clears it, type 5
  starts the pit (`0x80079714` = 1, countdown `0x80079720` = 5) unless
  `0x80079718` (already pitted). `0x80019A04(car)` runs it by state
  `0x80079724`: 0 enter (`0x80019B08`), 1 menu (`0x80019BF0`: Spin camera /
  Repair damage / Exit pit, selected zone `0x80079190`), 2 exit
  (`0x80019B64`). `0x80044EB8(car, zone 0-5)` repairs a zone by 400 and
  reshapes the car.
* Saves (GENERAL): `0x801E777C(buf, tag)` builds the config (0x1010) and game
  (0x3030) records: 29 halfword globals, then 5 x 0x3AC from `0x800942C8`,
  20 x 0x36 from `0x8007F2F8`, 10 x 12 from `0x80090B4C`, 7 x 80 from
  `0x8007152C` (6520 bytes, the "SAVE_DATA" it prints); `0x801E7278` builds
  the replay (0x2020, 7208 bytes). `0x801E70E0` applies a loaded record by
  its tag. The card writer `0x8005C040(name, port, data)` (main) creates
  "BASCUS-94350<name>" (1 block) and writes a 0x200-byte header from
  `0x8005C100` ("SC", 0x11, 1, the Shift-JIS title "ＤＤ２　<name>", icon
  palette `0x801ECA04`, 16x16 icon `0x801EC984`), then 0x1E00 bytes of the
  record.
* Track and car inventory (checked for unused content; none found playable
  only by hacking):
  * 11 track folders `LEV1`..`LEVB` = 11 names in FRONTEND = 11 pictures
    `TRACK01`..`TRACK11` (`LEV0\LEVEL.SPR`); 7 race tracks (Pine Hills, Chalk
    Canyon, S.C.A. Motorplex, Caprio County, Black Sail Valley, Liberty City,
    Ultimate Destruction) and 4 arenas (Red Pike, The Colosseum, The Pit,
    Death Bowl), all reachable through the 7 / 4 unlock maximum. `LEV0` =
    front end, `LEVF` = results / end of season, `LEVC` = development team
    photo gallery (sprites `TONY`, `MARTIN`, ...), loaded by the `ToNyPaRk`
    cheat (`0x801CE7B0`: `0x8004E3A4(0xC, 1)`).
  * Player car class `0x80079750`: 0..2 (Rookie / Amateur / Pro, wraps in
    `0x801CAE80`), pictures `CAR1`..`CAR3`; `0x8003FD18` copies it to every
    car (+0x15C). Player paint `CLT01A2/A3/B2/B3` beside `CLUT01x`.
  * Driver numbers per car slot: 20 bytes at `0x80070948` (1, 0, 7, 13, 17,
    35, 37, 40, 42, 47, 50, 52, 53, 64, 66, 69, 77, 82, 88, 99). Paint is a
    palette swap per number (`CLUTnnA..E`, far LOD `SMCLnnA/B`), except slot
    18 = #88: its own textures (`BUMP88A`, `FRNT88A`, `ROOF88A`, ...) on every
    track, special-cased at `0x80011EDC`, `0x8001B304`, `0x80033B98`,
    `0x80034AC0`. It races as a normal opponent.
  * Player 2 paint `CLT02*` exists only in `LEV1`, `LEV4`, `LEV5`, `LEVA`,
    `LEVB` (presumably for Multiplayer, Race Type handler `0x801D2C04`: race
    type 3, 20 cars; per-track availability not checked).
  * Never named by any code (main EXE, FRONTEND, GENERAL, RESULTS, FMV EXEs):
    `1.RAW`..`6.RAW`, `DD2REN.RAW`, `DEMO2.RAW`, `LEV0\SCELOGO.RAW`,
    `LEV0\SONY.RAW`; only `COPYRITE.RAW` and `LOADING.RAW` are loaded.
* Pit menu words (race textures, 5-px font): SPIN CAMERA 43x5, REPAIR DAMAGE
  47x5, EXIT PIT 31x5 (`kSigs` in `hud_hd.cpp`); its button icons are the
  front-end glyph uploads, so they follow the HD art and the Xbox variants.

* Controller screen (Configuration -> Select Controller -> a pad type): the
  pad is a 3D model of ~200 untextured GTE polygons (flat / Gouraud tris and
  quads), screen box about x 93..224, y 70..172; its header icon is the 40x40
  upload c7ee5904. The prompt glyphs depend on the pad type the game sees: a
  digital pad gets the PlayStation symbols (dcd6ff8d cross, cb09214b circle,
  7370b574 square, a0322678 triangle, ea732259 Start), a NeGcon (the
  recomp's default) its own 16x16 I df07e516, II c0940f11, A ae5c277c,
  B 7a6f7320 and Start 2d76bc29. Scripted runs report a digital pad unless
  `DD2_FAKE_NEGCON` is set, so NeGcon-only art needs that to be captured.

## New hooks (gameplay.cpp)

* `0x80026750` AI controls: throttle +0x88 scaled per difficulty (the raw
  value is put back before the next call so it never compounds); grip +0x90
  scaled for Hard, the same way. Catch-up scales both again by the car's gap
  to the player: progress = lap (record +0x0C) * lap length + distance into
  the lap (record +0x0A, restarts at the line; the lap length is the largest
  distance seen, ~280 on Pine Hills; ~26 units a second at racing speed).
  A per-car hold builds up while a car stays outside the dead zone, so a
  steady gap still closes. Skipped in arenas (track type `0x80079BE4` >= 8)
  and attract mode.
* `0x8003CAE8(car)` physics, `0x8003E724(car)` low-speed slide stop: the
  car's ground record (pointer at `0x8008427C + car * 44`, the word before
  its track record) has the surface type in bits 1-2 of its first halfword;
  grip +0x90 and the drive force are scaled by the s32 tables `0x80070CD0` /
  `0x80070CD8` [type] (0 road 4096 / 4096, 1 sand 1024 / 2048; the two
  tables overlap, only types 0 and 1 occur), and the slide stop uses the
  grip entry. Chalk Canyon (track type 2): the first jump takes off at
  section 193 and lands at 208-215 in sand (201-235); with `sand_grip` the
  sand entries are 3072 / 4096 there (sections 195-240) for those two calls.
  In a 12000-frame headless practice the computer drivers got through it 7
  times (18 cars stuck at the end) originally, 34 times (4) with it.
  `DD2_SANDLOG=1` logs each car's surface and section changes,
  `DD2_SAND_TUNE=grip,drive` sets the two values.
* `0x80019BF0` pit menu: with auto repair, every zone repaired in full, then
  `0x80019B64` leaves the pit.
* AI pit stops (in `hook_ai_controls`): track sections (`*0x80079A5C`, linked
  by +0x18 next): +4 kind (1 road, 8 fork with the branch at +0x20, 9 merge),
  +5 cross-section points, +6 event (dispatched for every car by `0x8004820C`
  through `0x80070F84`; 3 pit zone, 4 zone end, 5 pit box, all player-only:
  each handler returns for car != 0), +0x12 index (a pit lane's sections reuse
  the indices of the road beside them, so the AI's per-section script still
  works there), +0x14 first point in the strip at `*0x80079B64` (s32 x, y, z;
  world = point * 4096), +0x16 distance (64 per section). Per car, 44 bytes
  at `0x80084280` (+0 section, +4 previous, +8 index, +0x0C the AI's target
  line across the road, clamped at the edge, +0x16 lane 0..3, +0x17 section
  changed), +0x1C previous section. The computer drivers always keep to the
  road at a fork. Writing the lane's first section into +0 every frame the car
  is over the fork puts it in the pit lane (the game moves it back while it is
  still inside the fork); done from where it is, it is shoved through the
  lane's wall (~570 damage), so the car is steered there first (car +0x84
  replaced after the AI's update; negative = turning towards z+ while
  travelling x-, Pine Hills).
  Pit lanes (practice track select order 0..6): Pine Hills fork 214, the lane
  is the branch (60 sections, box 241); Chalk Canyon fork 508, S.C.A.
  Motorplex 339 and Black Sail Valley 296, where the lane is the fork's own
  next section and the road the branch (box 538 / 389 / 335). Caprio County,
  Liberty City and Ultimate Destruction have none (their forks are other
  routes). Section points are not the road's edges (the road runs past them
  on Chalk Canyon, a wall stands inside them on Motorplex) and a few sections
  (kind 4 on Motorplex) have skewed cross lines; the steering is a pure
  pursuit of aim points carried back from the lane entry one section at a
  time (projected onto each cross line, skewed ones skipped, kept at the
  pit-side edge; the point ahead never further out than the current
  section's aim, or it cuts into the wall where the road widens), so bends
  and point order don't matter. The approach starts 12 sections out, more
  for a fast car (Motorplex: 600-750 into a bend), with hard braking to 330;
  the switch accepts up to 1800 off the lane's centre (no wall there yet). Laps per track type
  = first s16 of the 6-byte entries at `0x80070D34` (10 on Pine Hills); the
  third s16 is the sections per lap (280, 604, ...).
* The player's pit stop: events 3 (pit zone `0x8007970C`, only if the car
  faces along the lane), 5 (box: `0x80079714` = 1, `0x8007971C` = 0,
  countdown `0x80079720` = 5, unless pitted `0x80079718`, set by the pit
  exit `0x80019B64`) and 4 (lane end: zone cleared, pitted cleared if
  `0x80079748` == 1: Stock Car; it is 0 in Wrecking Racing, set by the
  Race Mode menu when the race starts, so Wrecking Racing allows one stop a
  race) each run only on the frame the car is counted entering
  that section (track-state +0x17). A fast car can cross a section in one
  frame, skip an event and drive straight through the pits; every frame in
  the lane the recomp does what a skipped event would have done
  (`player_pit_tick`). `DD2_PLAYERPIT_TEST=n` pretends the player reached the
  box with both events missed (n player updates in).
* Race mode `0x80079748` (s32, the first of the saved halfword globals): 0
  Wrecking Racing, 1 Stock Car, written when the race starts (Race Mode
  screen: Wrecking Racing / Stock Car / Destruction Derby). AI catch-up runs
  only at 0.
* Damage arrows (`0x8001AC6C(car)`): six zones, front left / right +0xF0 /
  +0xF8, sides +0x114 / +0x100, rear +0x10C / +0x104; each arrow fades green
  -> yellow at 1842 -> red at 3684, flashes from 3684 (faster towards 4096)
  and goes dark at 4096. The computer drivers pit from 3684 (`ai_pits`).
* `0x8003CAC8` player controls: +0x88 scaled by the trigger travel
  (analogue throttle / brake).
* `0x80024E90` (existing object draw hook): a car's far object is swapped for
  its full-detail one, drawn with the emulated clock held.

* `0x8003FE3C` HUD speed (`hook_hud_speed`): writes the player's speed shown
  on the HUD to `0x8009568C` (s16, car +0x78 * 1843 / 4096 = mph; read by the
  HUD draw around `0x800230BC`). With `speed_units=kph` it is rewritten after
  the original as * 2966 / 4096.
* `0x8004E3A4(n, loop)` CD music (`hook_cd_play`): plays CD-DA track n + 1
  from the TOC at `0x8007C72C` (4 bytes per track, filled by CdGetToc at
  `0x8007C728`); loop flag at gp+1948. The race start (`0x8001174C`, return
  address `0x800117E4`) passes the track type, so each track has its own
  song. CD tracks, in the order of the CD player's list (FRONTEND
  `0x801D63C4`: usage names, then song titles): 2 Pine Hills, 3 Chalk
  Canyon, 4 Black Sail Valley, 5 Ultimate Destruction, 6 Caprio County,
  7 Liberty City, 8 SCA Motorplex, 9 The Colosseum, 10 The Pit, 11 Red Pike,
  12 Death Bowl, 13 title screens, 14 results, 15 end of season, 16-19 Bonus
  Tracks 1-4 (otherwise only heard in the CD player). Track type
  `0x80079BE4` = CD track - 1 (Colosseum 8, The Pit 9, Red Pike 10, Death
  Bowl 11 checked in RAM). The music plays with mode 0x05 (CD-DA + reports,
  no autopause).
* `0x80019810` camera update (hooked, `hook_camera_update`): whatever the
  mode (chase `0x80018690`, replay / race-end branch when `0x80079734` != 0,
  bumper view from the car object's matrix), it ends with the camera position
  (`0x8004F37C`, 3 x s32 at `0x80071770`) and rotation (`0x8004F404` from
  angles, 4096 = 360 deg, 3x3 s16 at `0x8007175C`, view = M (world - P)).
  Look-back turns the rig 180 deg about the vertical axis through the
  player's object (`0x80091244 + player * 648`): P' = 2C - P in x / z, columns
  0 and 2 of M negated; the game's own values are put back before the next
  update so the chase camera's smoothing never sees the turn.
* Track layout: a chain of sections (table `gp+2360` = `*0x80079A5C`; entry
  byte 0 = section type 1..9, dispatched at `0x800100C8`) over a vertex strip
  of 12-byte s32 x, y, z cross-section points (`gp+2624` = `*0x80079B64`).
  `0x80017A70(obj)` places an object on the track: obj+16 section pointer,
  +32 / +36 / +38 halfwords (+0x26 of a car advances steadily, ~1 per 400
  units), +40 section type. Per-car race records (`0x8009568C`, 20 bytes):
  +0x0A / +0x0E distance covered (both equal), +0x0C lap.
* Race loading bar: during the zoom it is the wall texture `462e4ff6` (HD
  art); afterwards the game draws two Gouraud quads straight to VRAM each
  frame (not in a display list), x 32..288, 12 px: used part 0x323232 ->
  black growing from the left, rest 0x36669B -> 0x89C9DF. With HD art the
  renderer draws them over the zoomed bar's last rectangle instead
  (`loading_bar()` in `render_d3d11.cpp`).
* Race sky with HD art (`sky_hd()` in `render_d3d11.cpp`): the first polygon
  of the dome (deepest OT entry) in a race display list becomes one quad over
  the drawing area whose pixels look up `hd/sky_<track>.png` (equirectangular,
  `tools/hd_sky.py`) by world direction = M^T ((x - OFX) / (H ws), (y - OFY) /
  H, 1), M = camera rotation `0x8007175C`; the rest of the dome is dropped.
  The camera matrix maps view y-down to world y-up (world +y is up).
* Word images found later: "Quit Game?" (pause menu Quit, 71x9
  `c9807331`), "DEMO MODE" (attract mode, 79x9 `09c6285e`). A message word
  whose corners matched a world vertex was taken for a 3D sprite on some
  frames (no widescreen squeeze, sub-pixel position): the "Race Over"
  banner jumped. Race messages now always take the 2D path.
* Destruction Derby arenas (Race Mode -> Destruction Derby -> Practice ->
  Select Track): track-select photos 128x80 (`df9a742a` Red Pike,
  `cd2c3e61` Colosseum, `eccc3fd2` The Pit, `55e218a5` Death Bowl), small
  cards 128x64 (`b0869973`, `43aff1a8`, `12c55976`, `b7200e00`), loading
  cards 256x128 (`29da1a78`, `8a723946`, `f29e39c3`, `040f58b6`).
* Name entry: the letter grid is one 256x92 4-bit image (upload `ed42bbb4`,
  drawn semi-transparent, mode 0) under the bracket cursor `e1a5e1cd`. Key
  centres x = 24 + 16 col, y ~ 10.4 + 17.4 row; DEL / END = columns 12 / 13
  of the last row. Its HD redraw (`keyboard()` in `hd_art.py`) is drawn with
  its own alpha, not halved. The grid is drawn at 0.75 width (192 px), and the
  cursor too: its texture is 24x17 but the brackets fill only the top-left
  16x16, one key pitch.
* Name-entry routine `0x801CDCD0(mode, max)`: championship calls (1, 1),
  Multiplayer (1, 10), hot-seat names one after another; a blank END ends
  the list once `mode` names are in. Mode >= 2 numbers the prompt ("%s player
  %d"); `hook_name_entry` passes 2 for Multiplayer, which mode 1 left unlabelled.

## Recompiler pitfalls found

* Delay slots that are also branch targets must be traced past the slot
  (`SquareRoot0` broke culling and exhausted the heap).
* The intro player's `setjmp` continuation (`0x80108940`) must be a function
  entry: interrupts re-enter there via `SetCustomExitFromException`.
* Jump tables resolved only in the final analysis pass (spilled tables) add
  case code whose `jal` targets were never registered: FRONTEND `0x801D2C8C`
  is called only from case 4 of the table at `0x801CABDC` (main menu
  quick-select, Square/Circle) and crashed with "call to unknown code". The
  final pass now repeats until no call target is new.
* The same holds across modules: FRONTEND's credits screen calls main
  `0x8004C5A8` only from such a late-resolved case, so main never got the
  function ("call to unknown code 8004c5a8" when viewing the credits). The
  final pass now feeds cross-module call targets back to the other module
  and repeats until no module gains an entry.

## Enhancement hooks

Registered in `recomp/recomp.py` (`main.hooks`), implemented in `runtime/hooks.cpp`.
The original body is emitted as `<func>_orig`; the hook wraps it.

* `0x8004F0C0` frustum setup: after it runs, the horizontal plane normal is
  rebuilt with `tan' = tan / ws_scale` (45 deg -> 53 deg half-angle at 16:9).
* `0x8004F2E0` set clip range (a0 near, a1 far -> gp+1964/1968): far is
  multiplied by `draw_distance`, or unlimited with `full_track`. Both the
  object test (`0x80024FBC`) and `0x80024E90` read these values.
* Full track (`full_track=1`): `0x80026098` (after the original) decodes
  every zone into extension RAM (`0x80800000+`, host memory the PS1 does not
  have) with the game's own decompressor and object init (`0x8005AEC0`);
  `0x80025314` draws all of them; `0x80026164` evicts their cached models.
  The game's streamer keeps running so its timing is unchanged: objects it
  would have drawn (zone streamed and inside the original far clip) cost
  emulated time as usual, everything extra is drawn with the emulated clock
  and interrupts held. `0x80024E90` does the same for cars beyond the
  original far clip.
* Extended GTE depth (`g_gte_far`, on while full-track zones are active):
  RTPS/RTPT points deeper than 24576 are projected from their true depth
  without IR/SZ overflow flags, and SZ is squeezed smoothly into
  24576..32767 so OTZ stays inside the ordering table.
* Primitive arenas: `0x8005B2F8(size)` mallocs two arenas for GPU packets
  (race: 2 x 256KB; the first gets a free list used by `0x8005B3F0`) and
  stores them at gp+2668, gp+2416, `0x80079B94`, `0x80079A98`. When an arena
  is full the game silently drops every later object. With the whole track
  drawn it is full every frame, which loses the zones drawn last (holes in
  the scenery near the car, the max-depth backdrop showing through). With
  `full_track` the hook puts them in extension RAM (`EXT_PRIM`, 2 x 1MB;
  ~400KB used on Chalk Canyon). Packet links are 24-bit, so the GPU DMA
  walker reads 0x800000+ from extension RAM and ends a list only at a bit-23
  link outside the arenas.
* Far ordering (`runtime/otsort.cpp`): the race OT has 8704 entries
  (OTZ = SZ/4, ZSF4 = 256, plus per-object offsets such as +512 for
  scenery), so the squeeze leaves ~2048 entries for 24576..~125000 units.
  Every AVSZ3/4 under `g_gte_far` records the OTZ the true depths would give,
  keyed by the polygon's three SXY values; the GPU list walk (OT ranges taken
  from OTC DMA) replays the packets of the far range sorted by that true OTZ
  plus the game's own offset (entry - squeezed OTZ).
* Race position markers (`0x800248A0`, hooked): the "1ST" / "2ND" / "3RD"
  sprites over the three leading opponents. Per car: rank = s16 at
  `0x8009568E + car*20` (1..3), not the player (`0x80079164`), visible flag
  (`0x8009129C + car*648`, written by the car draw `0x8001D234` from
  `0x80024E90`'s result) = 1; offset = low 16 bits of car position
  (`0x80091244`) minus camera (`0x80071770`), RTPS with the camera rotation
  (`0x8007175C`) and the marker lift (`0x800105DC`) as translation; drawn if
  SZ is 257..32767 as POLY_FT4 `0x80079F64 + (rank-1)*80 + list*40` (31x25,
  x-16..x+15, y-35..y-10) linked at OT SZ/4. With the far clip raised a car
  32768+ units away wrapped the 16-bit offset and its marker appeared at a
  wrong spot; the hook hides such cars (and every marker past the
  extended-depth start, whose true depth it records for the far re-sort)
  from the original and projects them from the 32-bit offset.
* Particles (smoke, dust, sparks): 100 slots of 176 bytes from `0x8009741C`,
  updated by `0x8002E3EC`, each drawn by `0x8002E61C` (replaced by
  `hook_particle_draw`): position +80/+84/+88 minus camera in 16 bits, RTPS,
  FLAG mask `0x01C66000`, half-size = s32 at +120 / SZ (< 80), square
  POLY_FT4 at slot + list*40 linked at OT SZ/4, colour fogged with DPCS. Same
  16-bit wrap as the markers (far smoke drawn over nearer buildings); the hook
  uses the 32-bit offset, sizes far puffs from the true depth, records it for
  the far re-sort and squeezes the half-width by the widescreen factor.
* Geometry correction by packet address: DD2's renderers (`0x80058C68` track
  zones, `0x80058274`, `0x80052D44` / `0x80053D04` / `0x80055258` models,
  `0x80055D28` menu wall, ...) store SXY0..2 straight into the GPU packet with
  SWC2. Each SWC2 of an SXY register records its projection by RAM address
  (direct-mapped over main RAM and the extension packet arenas); the DMA walker
  passes every word's address to the GPU, which takes that projection while the
  word still holds the stored value. ~95% of race polygons resolve this way,
  so distant geometry no longer depends on guessing between the many points
  that share one integer pixel (averaging them made far cars, track and
  scenery wobble by up to a pixel). `0x80055440` (guard-band clipping) copies
  SXY through a stack buffer and still uses the lookups below.
* Guard-band squeeze: `0x80053E74`, `0x80054894`, `0x80055440` and
  `0x80056140` (near track and scenery quads) do not clip. Every corner past
  x 660 / -340 is slid along the ray from the screen centre (160, 120) onto
  that line (`y = 120 +- (y - 120) * 500 / (x - 160)`), then one past
  y 370 / -130 onto that one (`x = 160 +- (x - 160) * 250 / (y - 120)`), and
  written into the packet with the uv unchanged. They draw without checking
  FLAG, so a corner can be saturated at +-1024 too. A squeezed corner matched
  no projection, its polygon lost perspective correction, and whether a near
  wall or road quad crossed the band changed frame to frame: its texture
  jumped between affine and perspective, and cracks opened against its
  neighbours. `gte.cpp` repeats the squeeze on every projection in front of
  the camera and files it again under the squeezed XY (`pgxp_record_alias`,
  same seq, true sub-pixel position and depth), so those corners are drawn
  where the point really projects. `record_poly` also files each NCLIP /
  AVSZ polygon under its squeezed corners (every non-degenerate three), so
  most squeezed quads resolve exactly as a whole; two corners squeezed onto
  one point otherwise take distinct projections in projection order. RTPT's
  FLAG is now judged per vertex for precision: one saturated corner made the
  other two of its RTPT imprecise.
* Corners behind the camera (z < 0), and corners whose divide overflowed
  close to it, keep their true projection with the signed depth as w
  (`rtp_one` files them as aliases). The renderer clips such polygons on the
  CPU in homogeneous space (`clip_poly`: w >= 8 and the scissor rectangle
  plus a few pixels) before drawing them perspective-correct; the GPU itself
  drops triangles with w < 0 or coordinates far past its guard band, which
  tore holes in the road and walls under the camera on Chalk Canyon. Depth
  is not completed across the camera plane (`complete_depth` refuses w <= 0),
  and a polygon that cannot be drawn in perspective falls back to its integer
  corners as a whole. The wall the chase camera swings into on Track 2's
  pit straight can still fill the screen when the car hugs it.
* Packet association: several corners of a road quad under the camera can
  all squeeze to the same word (0172ff58), so the screen XY alone cannot say
  which projection belongs to which corner. After NCLIP/AVSZ, `record_poly`
  leaves the polygon's corners pending; the next stores of those words into
  RAM (`mem_w32`, `mem_w16`, and `slow_write` for the extended primitive
  arenas at 0x80A00000) file each one under its packet address, in corner
  order, so the GPU resolves each corner exactly.
* NCLIP with a corner behind the camera or saturated: the game culls on the
  sign of MAC0, and its integer corners say nothing there (a behind-camera
  corner is mirrored through the centre, a saturated one sits at +-1024), so
  road and wall quads next to the chase camera were culled for single
  frames and left holes onto the sky. Where the true projections of all
  three corners are known (`squeezable`), the facing is the sign of the
  homogeneous determinant: the screen-space area times w0 * w1 * w2, so an
  odd number of corners behind the camera turns it round.
* A wall quad the car is scraping along can still go missing for a frame
  (Chalk Canyon, frame 3825 of the scripted run below): the game does not
  emit it, and not because of NCLIP. The native reference shows the same gap.
* Stale ordering tables: the menus clear two 1024-entry tables
  (0x800AC004 and 0x800AD008); a race clears two of 8704 entries starting at
  the same address. `ot_cleared` kept the old ranges, so entries 1023 and
  2048 of the first race table still counted as a table's deepest entry, and
  every polygon linked there was flagged as backdrop: drawn affine, and with
  the HD sky dropped altogether. Road and wall quads at those two depths
  (some way ahead of the car) blinked out on every other frame they crossed
  them. A newly cleared table now replaces any range it overlaps.
* The GTE truncates IR1/IR2 before the divide, so its integer result can lie
  up to `1 + h / z` pixels from the true projection: ~1.9 px for the car on
  the car select screen (h = 240, z ~ 280). A fixed 1.5 px sanity limit
  dropped a sixth of its corners to integer positions (and their polygons to
  affine texturing) as the car turned; the limit is now `1.5 + h / z`.
* Geometry correction per polygon: NCLIP/AVSZ3/AVSZ4 record the projections
  behind SXY0..2 (and the one pushed out before them, for quads), keyed by the
  screen vertices; the GPU takes those exact projections and falls back to
  the per-vertex table only for vertices not found. Distant vertices share
  pixels, and a wrong pick warped textures.
* Crack-free corners: depth (w) is chosen per polygon, but a corner's screen
  position depends only on its integer XY word (`pgxp_shared_pos`): the
  projections made for the current display list at that pixel (seq above the
  last OT list drawn) give the position, or their average when several
  distinct points share the pixel. Picking per polygon let two road tiles
  put a shared far corner in different places, opening cracks that showed
  the dirt and black background through the road. Address-exact corners
  are not averaged; they only snap to the earliest projection of the list
  within 0.25 px (one world point projected by two neighbouring objects).
* Texel clamp: 3D primitives keep every texel (point sampling and the far
  footprint average, not only bilinear) inside their own uv rectangle.
  Perspective-correct uv at an edge reached one texel past it, and on Black
  Sail Valley the grass beside the road texture showed as green dashed lines
  along distant road seams.
* Bilinear filtering (`texture_filter`, 3D primitives only so the HUD and
  menus stay sharp): the four texels are clamped to the primitive's own uv
  rectangle (whole quad, passed per vertex) since neighbouring texels on a
  page usually belong to another texture. The sky is 64x64 panels on separate
  pages/CLUTs, so each panel edge keeps a one-texel step.
* Sky: a GTE-projected dome of 64x64 panels linked at the deepest entry of
  the race OT (`g_dma_backdrop`). Its vertex depths vary 3-4x inside a
  panel (it is not centred like a real sphere) and the textures were
  painted for affine mapping, so perspective-correct texturing pulled them
  into streaks radiating from the horizon. Backdrop polygons keep sub-pixel
  positions but are drawn affine, like the PS1.
* HD texturing averages up to 4x4 texels over a pixel's footprint when it is
  minified (> 1.5 texels/pixel): far road strips span a 64-texel texture in
  under a native pixel and point sampling streaked and shimmered.
* HD HUD (`runtime/hud_hd.cpp`): the race HUD is ~30 textured quads in
  static packets from `0x8007A0CC` (start lights just before, ~`0x79C94`):
  label panels (71x10), an 11x10 digit font (`0123456789/:`), a 31x29
  position font, the unit label (15x7), the damage display (car 31x63 plus
  arrow rows 31x7/31x7/31x8: front, side, rear) and the start lights
  (housing 63x63, four 31x31 lamps). Every track packs this artwork into
  VRAM at its own pages, coordinates and CLUTs (Pine Hills: digits page 0x15,
  Chalk Canyon: 0x19, ...), so sprites are matched by uv size + FNV-1a of
  the raw texture indices only. Damage is shown only through the arrow CLUT:
  light shades at entries 1/3, 5/7, 9/11 (left/right per row) fade from
  green 0x03E0 towards red. Lamps are lit the same way (the lamp palette
  brightens; one lamp texture serves red and green). `DD2_HUDLOG=1` logs
  every candidate sprite's hash and writes `vram_raw.bin` (BMP VRAM dumps
  lose bit 15, which is index data for 4/8-bit textures). Packets in
  `0x79C94`-`0x7A914` are forced to screen space (no PGXP): their corners
  can match a world vertex projected onto the same pixel, which made the
  quad count as 3D at fixed spots of some tracks and bypass the HD HUD.
  The race position markers (packets `0x79F64`-`0x7A04C`, sprite hashes
  `133107af` / `89bf25bf` / `fd80a859`, 31x25) are drawn from
  `hd/race_marker1..3.png` (`tools/hd_art.py`) in their list position, so
  nearer cars and scenery still cover them.
* Text system (main EXE, used by every front-end screen): `0x8004C648(ot, fmt)`
  creates a string object (96 bytes in the table at gp+2208 = `*0x800799C4`,
  +82 s16 glyph count, +90 OT entry; last object index gp+1928 =
  `0x800798AC`, glyphs in use gp+1936 = `0x800798B4`), formatting `%` codes
  through the jump table at `0x80010C00`. Each glyph is one POLY_FT4 (40 bytes)
  in two packet buffers `*0x800799B8` / `*0x800799BC` (one per display list),
  in object order; the character of glyph i is `charbuf[i]` (gp+2204 =
  `*0x800799C0`, 512 max) and its uv comes from the font table
  (`(c - 32) * 4`: u, v, w, h). `0x8004D42C` animates every object per frame
  (colour fades `0x8004D8A8`, positions `0x8004E128`); text is placed through
  the GTE, so its glyphs reach the renderer as "3D" sprites. In a race the
  table holds unrelated data (non-ASCII), and the pause menu / messages are
  prebuilt line images in the race textures (`PAUSED`, `SFXVOL`, `RETIRE`,
  ... named at `0x800796A0`).
* HD text (`runtime/render_d3d11.cpp` `push_text_glyph`, `runtime/hud_hd.cpp`
  `text_glyph`): a glyph packet is mapped back to its character; the string's
  cap line and baseline come from the ink of all its glyph textures, its fill
  colour from the glyph's CLUT colours times the packet colour, and STP +
  semi mode pick the blend. The vector glyph is drawn into the scaled VRAM
  target in place of the sprite (premultiplied coverage), laid out with the
  font's own advances spread over the original string's ink span.
* Word images (`HUD_WORD` in `kSigs`, matched like the HUD by uv size + index
  hash): race messages, pause items, the retire prompt (95x9 + Yes/No 31x14)
  and the 5-6 px button-hint labels. They are drawn into the VRAM target in
  list order (`push_word`), stretched over the image's ink box, so fades and
  the widescreen HUD squeeze apply as for the sprite. `DD2_HUDLOG=2` prints
  the shape of every unknown small sprite as ASCII to identify new words.
  The pause screen and retire prompt are not "3D" frames, and front-end labels
  are placed through the GTE; neither path may require a race frame.
* Frozen frames: the race loading screen (the menu wall zooms into the
  track card through the GTE, then only the progress bar is drawn, directly,
  2 quads a frame) and the pause menu (~15 2D quads) draw over the last 3D
  image left in VRAM, which is already widened. The renderer leaves 16:9 only
  after a clear / upload / copy covering a frame buffer or an opaque
  full-screen 2D primitive (`wipe()` in `render_d3d11.cpp`); a full-screen
  picture upload switches at once (the loading screen after a race was
  stretched for its first ~80 frames).
* Loading screens: two 320x256 pictures, the boot one (`af17f1106880255a`)
  and the one between a race and the Race Over menu (`4cad5da1dab37702`, the
  same art without the copyright line); `hd_art.py` redraws both.
* Race end: the player's lap is the s16 at `0x80095698` (shown as max(lap, 1),
  clamped to the track's lap count, the first s16 of each 6-byte entry at
  `0x80070D34`); a lap above the count ends the race ("Race Over" banner, then
  the RESULTS.BIN Race Over menu).
* BIOS heap: an overflow arena in extension RAM (`0x80C00000+`) is used only
  once the real heap is full (extra cached models).

* HD artwork (`runtime/hd_assets.cpp`, `tools/hd_art.py`, `tools/hd_redraw.py`): every VRAM
  upload (GP0 A0) is keyed by FNV-1a 64 of its size and data; a PNG with that
  name turns the uploaded rectangle into a replaced region. Textured
  primitives whose uv box lies inside a region sample the PNG instead
  (normalised uv, PS1 blend modes mapped to premultiplied alpha); a 15-bit
  upload with the PNG's proportions (the 320x256 boot loading screen) is
  blitted into the scaled VRAM target. Regions follow VRAM copies and die on
  any other write. Palette art is drawn with a tint = mean colour of its
  texels under the current CLUT / mean colour of the PNG, so CLUT fades still
  work; when `hd/refmean.txt` lists the image, the divisor is the mean of
  the texels it was drawn from instead (redrawn art, `tools/hd_art.py`, has
  colours of its own). Front-end layout found this way: the menu background is a 3D plane
  of 80 32x32 4-bit tiles (10x8, one CLUT each, table in `hd_redraw.py`);
  buttons are opaque 64x62 / 48x46 / 40x40 8-bit squares with concrete baked
  in; the main logo is 256x128 8-bit; the in-menu logo is 256x59 + 64x59; a
  "DD2" banner is ten 32x64 strips; the race loading card is 256x128 8-bit
  per track. `1.RAW`..`6.RAW` / `DD2REN.RAW` in DIRINFO (163840 bytes) are not
  plain 15-bit images and were not seen on these screens.
* Selection ring (`210c9f54` 64x64 for the 64x62 buttons, `ae746176` 48x48 for
  the 48x46 ones): the game draws it after the button at a position of its
  own, and the offset from the button is not the same everywhere. Measured
  with `DD2_HDLOG` (draw boxes in VRAM units, 0.75 per texel across, 1 down),
  the ring's left edge relative to its button's is -0.8 on the main menu's
  big buttons, 0 on its small ones and on Go, +0.8 on Race Mode's second and
  third buttons, 0 on Information's second, +1.5 on Configuration's first;
  in button texels the HD ring ended 0.3 to 3.4 off the socket, worst on
  Configuration, Race Mode, Go, the memory card and CD player buttons. The
  renderer (`align_ring`) now remembers where each see-through HD image was
  last drawn and the centre of its coverage (a button's socket), and moves
  each ring so the centre of its brightness lands on the socket of the
  button under it (one about its size, within a fifth of the ring's width).

## Debug aids

* `--press LIST` and `--shots F1,F2,...` work in the windowed build:
  scripted pad input, and `shot_NNNNN.bmp` (HD output) plus
  `native_NNNNN.bmp` (native-resolution software reference) at those frames.
* `DD2_PRIMLOG=N[,COUNT]`: log every GPU primitive of frames N..N+COUNT-1 (default 4) to
  `primlog.txt` (DMA list, ordering-table entry, packet address, words;
  `*` marks a vertex that matches a GTE projection; each polygon is followed
  by a `->` line with the positions, depths and perspective/sky flags it was
  drawn with; a `clip` line follows each triangle cut at the camera plane).
* Scripted lap of Chalk Canyon for hole hunting: the practice script below
  with one `right` at Track Select and `cross@2600+4000`, `--shots` every
  2 frames from 2900; a hole shows the HD sky's flat haze colour in the lower
  half of the picture. Shot N shows the list logged as frame N - 3.
* `DD2_POKE=ADDR:VAL:SIZE@F0-F1,...`: write VAL (hex, SIZE 1/2/4) to ADDR on
  every vblank of frames F0..F1, e.g. `80095698:b:2@3700-3702` finishes a
  10-lap race at once. `DD2_HUDLOG=2` also logs every other 2D sprite (size,
  hash, position) of race frames.
* `DD2_FT_GAME_ONLY=1`: full-track mode but draw only what the game's own
  streaming would have (A/B comparisons with identical timing).
* `DD2_RAMSNAP=F1,F2,...`: main RAM to `ram_FFFFF.bin` at those vblanks.
* `DD2_MENU_TEST=F[,ROW[,CONFIRM]]`: screenshot of the in-game settings menu
  at frame F (`menu_test.bmp`). `DD2_FBLOG=1` logs the rumble signal,
  `DD2_ASLOG=1` the autosave state, `DD2_AI_TUNE=thr,grip` overrides the
  Easy / Hard AI factors. `DD2_CU_TUNE=level[,dead,full,slow,push]` sets the
  catch-up level and gaps (the headless build reads no ini), `DD2_CU_BIAS=n`
  counts the player n units further on, `DD2_CULOG=1` logs the field spread.
  `DD2_PITTEST=car` sends that car into the pits on its first lap,
  `DD2_PIT_TUNE=zone,lead,seconds` sets the pit rules, `DD2_PITLOG=1`
  traces each stop. Headless practice on another track: `start@200,right@1150,
  right@1250,cross@1350`, then `right` once per track (Track Select), `cross`,
  `right`, `down`, `down`, `cross` (Go), with `--unlock-tracks`.
* `DD2_FAKE_NEGCON=F,I,II` (headless): report a NeGcon (the script's buttons
  drive it), with the I / II travel fixed from frame F.
* Watch build (`-DRT_WATCH`): `DD2_WATCH=lo:hi` write watchpoints,
  `DD2_GTEPROF=frame` per-function GTE command counts over 10 frames.
