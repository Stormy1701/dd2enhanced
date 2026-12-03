# Destruction Derby 2 — Recompiled

<a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

**DD2 Enhanced** is a native Windows version of *Destruction Derby 2* (PlayStation, 1996), made
by statically recompiling the game's original MIPS code to C. The game runs at 1440p and up, in
true widescreen, with corrected geometry, the whole track drawn to the horizon, a redrawn HD
HUD, HD menus and artwork, modern controllers with analogue throttle and brake, and a set of
optional quality-of-life changes. All of it can be set from a launcher or from an in-game menu.

![Racing at Pine Hills: HD HUD, widescreen, position markers](docs/screenshots/race_markers.jpg)

> **Bring your own disc.** This project contains no game data and downloads none. It runs from
> your own copy of the North American disc (**SCUS-94350**, *Destruction Derby 2 (USA, Canada)*)
> as a `.cue` / `.bin` or `.chd` image.
>
> This is an unofficial fan project. It is not made, endorsed or supported by Sony Interactive
> Entertainment or Reflections Interactive and has no connection with them. *Destruction Derby*
> is a trademark of its owners.

**[Download the latest release](https://github.com/Stormy1701/dd2enhanced/releases/latest)**

---

## What's new in 0.1.6

- **Road and walls near the camera**: polygons no longer blink out onto the sky, tear behind the
  chase camera, or flip between warped and straight textures at the screen edge.
- **Stock Car HUD in HD**: HD Lap Time / Fastest Lap labels with `MM:SS.hh` times, and centred
  start lamps. The Total Destruction clock is shown as `MM:SS.hh` too.
- **Menu selection ring**: centred on its button on every menu screen.

Full notes: [docs/release-notes/v0.1.6.md](docs/release-notes/v0.1.6.md).

### 0.1.5

- **CHD disc images**: play from a `.chd` image (made with `chdman createcd`) as well as
  `.cue` / `.bin`, CD music included. The launcher, the startup disc search and RecompLauncher
  all accept it.
- **Keyboard left / right in menus**: with the NeGcon controller setting, the arrow keys (and
  the stick) now move left / right on menu screens.
- **Championship Race Over in HD**: the buttons and header icon on the championship Race Over
  screen use HD artwork, with a new podium icon.
- **Widescreen menu edges**: the side strips beside the moving menu wall follow its edges instead
  of stair-stepping at the edge of the 4:3 picture.

Full notes: [docs/release-notes/v0.1.5.md](docs/release-notes/v0.1.5.md).

### 0.1.4

- **Chalk Canyon sand**: the sand below Chalk Canyon's first jump could leave a car stuck for good
  (computer drivers too). It now has enough grip to drive out; sand elsewhere is unchanged. Set
  **Chalk Canyon sand** to *Original* in the launcher's **Game** tab or the in-game settings menu
  for the game's own behaviour (`sand_grip=0`).

Full notes: [docs/release-notes/v0.1.4.md](docs/release-notes/v0.1.4.md).

### 0.1.3

- **Multiplayer name entry**: Wrecking Racing and Stock Car multiplayer take turns for up to 10
  players. The prompt now says whose turn it is ("Enter your name player 2"), so pressing END no
  longer looks like it throws your name away. Press END with an empty name to finish the list.
- **Keyboard cursor**: on the name-entry keyboard the HD cursor fits one key instead of reaching
  over its neighbours.
- **Pressed buttons in HD**: buttons that turn dark while held (Race Mode, Race Type, memory card,
  Centre Screen, CD player and others) keep their HD artwork.
- **Disc check**: the launcher and the game check that the image is Destruction Derby 2 (USA,
  Canada), SCUS-94350, and say what's wrong if it isn't. **Search again** looks in the program's
  folder and the folders directly inside it.
- **CD music** plays from disc images that keep every track in one `.bin`, or that use `PREGAP`.

Full notes: [docs/release-notes/v0.1.3.md](docs/release-notes/v0.1.3.md).

### 0.1.2

- **RecompLauncher support**: install and play from [RecompLauncher](https://recomplauncher.com).
  Drop in your `.cue`, and the most-used settings are on the game's page there. Releases now also
  come as a portable `dd2recomp-<version>-Windows-x64.zip`.
- **`--data <folder>`**: keeps the settings, saves, screenshots and log in one folder.

Full notes: [docs/release-notes/v0.1.2.md](docs/release-notes/v0.1.2.md).

### 0.1.1

- **AI catch-up** (experimental, on by default): Wrecking Racing races stay close. Computer
  drivers well ahead of you ease off and those well behind push harder, building up the longer
  the gap lasts. *Mild* or *Strong* in the in-game menu; Stock Car races are unchanged.
- **AI pit stops** (experimental, on by default): on Pine Hills, Chalk Canyon, S.C.A. Motorplex
  and Black Sail Valley, a computer driver whose damage arrow starts flashing pulls into the pits,
  stops at the box, is repaired and rejoins the race, once a race.
- **Your pit stop at speed**: entering the pit lane fast no longer drives you straight through
  without stopping.
- Both new options are in the launcher's **Game** tab and the in-game settings menu.

Full notes: [docs/release-notes/v0.1.1.md](docs/release-notes/v0.1.1.md).

---

## Contents

- [What's new in 0.1.5](#whats-new-in-015)
- [Installing](#installing)
- [The launcher](#the-launcher)
- [Enhancements at a glance](#enhancements-at-a-glance)
- [Graphics](#graphics)
- [HD presentation](#hd-presentation)
- [Controls and controllers](#controls-and-controllers)
- [Gameplay options](#gameplay-options)
- [In-game settings menu](#in-game-settings-menu)
- [Updates](#updates)
- [Keys and command line](#keys-and-command-line)
- [Settings file reference](#settings-file-reference)
- [Where things are](#where-things-are)
- [Building from source](#building-from-source)
- [How it works](#how-it-works)

---

## Installing

1. Download `dd2recomp-<version>-setup.exe` from the
   [releases page](https://github.com/Stormy1701/dd2enhanced/releases/latest) and run it.
   - It installs for your user only (no administrator rights needed) into
     `%LOCALAPPDATA%\Programs\DD2 Recomp`, with a Start menu entry and an optional desktop icon.
   - The setup and program are not code-signed. If Windows SmartScreen says *"Windows protected
     your PC"*, choose **More info**, then **Run anyway**.
2. Make a disc image of your *Destruction Derby 2 (USA)* disc as `.cue` + `.bin` files (a
   Redump-style dump with one `.bin` per track works as is, and so does one combined `.bin`, CD
   music included), or as a `.chd` (`chdman createcd` from that `.cue`).
3. Start the game. The launcher opens; choose your `.cue` or `.chd` file with **Choose image...**, or drop it
   onto the window. If the disc folder sits next to the program, it's found by itself.
4. Press **Play**.

**Requirements:** Windows 10 or 11, 64-bit, and a graphics card with a Direct3D 11 driver.
A controller is recommended; keyboard works too.

**With [RecompLauncher](https://recomplauncher.com):** install it from there, drop in your `.cue`
or `.chd` file when it asks, and press Play. The launcher checks the disc, keeps the most-used settings on the
game's page and installs new releases itself. It uses the portable
`dd2recomp-<version>-Windows-x64.zip` from each release, and keeps the settings, saves,
screenshots and log in the game's `recompdata` folder.

---

## The launcher

The launcher opens before the game. It checks your disc image and holds the most-used
settings, all saved to `dd2recomp.ini`. Mouse, keyboard (arrows, Tab, Enter, Ctrl+Tab between
tabs) and controller (D-pad or stick, **A** to select, **B** back, **LB / RB** switch tabs, **Start**
plays) all work.

| Game | Video | System |
|---|---|---|
| ![Launcher, Game tab](docs/screenshots/launcher_game.jpg) | ![Launcher, Video tab](docs/screenshots/launcher_video.jpg) | ![Launcher, System tab](docs/screenshots/launcher_system.jpg) |

- **Game:** the disc check reads the `.cue` sheet and confirms every track file it lists is
  present (a `.chd` is one file and needs nothing beside it). **Play** stays disabled until the image is complete. Also here: controller type
  (NeGcon analogue or digital pad), skip the intro movie, show the launcher at startup,
  **Edit controls...** for the key and button bindings, and the experimental **AI catch-up** and
  **AI pit stops** (both on by default).
- **Video:** internal resolution, window or borderless fullscreen, widescreen and the widescreen
  HUD layout, draw distance, geometry correction, texture smoothing, HD HUD, HD menu text and HD
  artwork.
- **System:** update check and install, the program folder and the settings file.

Turn off **Show this window at startup** to boot straight into the game; the Start menu's
*"(settings)"* shortcut, or `dd2recomp --launcher`, brings it back.

---

## Enhancements at a glance

| | Original (PS1 settings) | Enhanced (defaults) |
|---|---|---|
| Race | ![Original renderer](docs/screenshots/race_original.jpg) | ![Enhanced renderer](docs/screenshots/race_markers.jpg) |
| Draw distance | ![Original draw distance](docs/screenshots/draw_distance_original.jpg) | ![Whole track drawn](docs/screenshots/draw_distance.jpg) |
| Main menu | ![Original menu](docs/screenshots/main_menu_original.jpg) | ![HD menu](docs/screenshots/main_menu.jpg) |

*Left: 320 x 240, 4:3, no geometry correction, the game's own draw distance, original HUD and
menu art. Right: the defaults, 1440p widescreen with every enhancement on. Every enhancement can
be switched on or off on its own.*

| Area | Enhancement | Setting |
|---|---|---|
| Graphics | Internal resolution up to 4K (default 1440p) | `render_width` / `render_height` |
| | True 16:9 widescreen (wider field of view, not stretched) | `widescreen` |
| | Geometry correction: no wobbly polygons or warping textures | `pgxp` |
| | Whole track drawn, no pop-in | `full_track`, `draw_distance` |
| | Full-detail opponent cars at any distance | `full_detail_cars` |
| | Smooth (bilinear) or sharp textures | `texture_filter` |
| | HD sky panorama per track | `hd_sky` |
| HD presentation | Race HUD redrawn at full resolution | `hud_style` |
| | Menu, results and message text redrawn with a vector font | `menu_style` |
| | Redrawn menu backgrounds, buttons, logos, loading screens, track cards | `menu_art` |
| | HUD kept 4:3, centred or pulled to the screen edges | `hud` |
| Controls | Xbox, DualSense, DualSense Edge, DualShock 4 and keyboard, all remappable | `[input]` |
| | Analogue steering, throttle and brake (emulated NeGcon) | `controller` |
| | Vibration and DualSense adaptive triggers and light bar | `vibration`, `trigger_effects` |
| | Xbox or PlayStation button prompts, following the pad you use | `prompts` |
| | Look back while racing | `look_back` |
| Gameplay | AI difficulty (Easy / Medium / Hard) | `ai_difficulty` |
| | AI catch-up, Wrecking Racing (Off / Mild / Strong, experimental) | `catch_up` |
| | AI pit stops (experimental) | `ai_pits` |
| | Automatic pit-stop repair | `auto_repair` |
| | Firmer sand at Chalk Canyon's first jump | `sand_grip` |
| | Championship autosave | `autosave` |
| | Speed in km/h or mph | `speed_units` |
| Quality of life | Launcher with disc check, in-game settings menu, updates from GitHub | |
| | Fast-forward (hold Tab), screenshots (F12), skip the intro | |

---

## Graphics

### Resolution and widescreen

The game draws into a scaled Direct3D 11 target: 1440p by default, choices from native
320 x 240 up to 4K. Widescreen widens the game's own 3D projection and the frustum it culls
against, so you see more of the track to the sides instead of a stretched picture. Smoke,
sparks and the position markers stay attached to the scene.

The HUD stays in 4:3 proportions. By default each HUD block is pulled to the nearest screen
edge (`hud=2`). `hud=1` keeps it centred, `hud=0` stretches it. Menus keep their 4:3 layout,
and with the HD artwork the menu's concrete wall continues into the sides to fill the screen.

![Race start, widescreen](docs/screenshots/race_start.jpg)

### Geometry correction

The PlayStation snaps every vertex to a whole pixel and maps textures without perspective,
which makes polygons jitter and textures swim. With `pgxp=1` vertices keep their sub-pixel
positions and textures are perspective-correct. Where several vertices land on the same pixel,
each polygon picks the projections that belong together, so the correction doesn't tear seams.

### Draw distance

On PS1 the track streams in zones and distant polygons are dropped, so scenery pops in a short
way ahead. With `full_track=1` (default) every zone of the track stays loaded and drawn, and the
GTE's 32767-unit depth limit is lifted, so the whole track is visible to the horizon. The game's
own frame timing is unchanged. `full_track=0` goes back to the game's streaming, with
`draw_distance` as a multiplier on its far clip (1.0 = original).

| Original | Whole track |
|---|---|
| ![Original draw distance](docs/screenshots/draw_distance_original.jpg) | ![Whole track](docs/screenshots/draw_distance.jpg) |

### Cars, textures and sky

- **Full-detail opponents** (`full_detail_cars=1`): every car keeps its near, full-detail model
  at any distance. The extra drawing costs no emulated time.
- **Texture filtering** (`texture_filter`): bilinear smoothing on the 3D scenery, or the sharp
  PS1 texels.
- **HD sky** (`hd_sky=1`, needs the HD artwork): the game's 64 x 64-panel sky dome is replaced
  in races by an HD panorama per track, lit to match that track, looked up per pixel from the
  race camera.

---

## HD presentation

### Race HUD

With `hud_style=1` (default) the race HUD is redrawn at output resolution instead of scaling
the 320 x 240 sprites:

- the speed, race points, position and lap panels are drawn with a vector font;
- the damage display is a vector car whose six arrows take the colours the game gives them;
- the start lights are redrawn lamp by lamp;
- the 1ST / 2ND / 3RD markers over the leading opponents are drawn from HD art and follow their
  car at any distance.

The sprites are recognised by their content, so this works on every track and arena.
`hud_style=0` shows the original artwork. Speed is shown in km/h by default (`speed_units=kph`,
the game's own value rescaled by a hook); `mph` restores the original.

![The HD HUD in a corner](docs/screenshots/race_corner.jpg)

### Menus, text and artwork

- **HD text** (`menu_style=1`): every string the game's text system draws (all front-end menus,
  Race Over, the results tables, name entry) is redrawn with the vector font, in the game's own
  draw order. Fades, shadows, colours and animations still apply. The word images (the "Race
  Over" banner, the pause menu, the "Retire from race?" prompt and the button hints) are
  recognised and redrawn the same way.
- **HD artwork** (`menu_art=1`, uses the `hd` folder that ships with the release): the menu
  backdrop, every round menu button and its selection ring, the logos, the controller-button
  glyphs (Xbox and PlayStation versions), the name-entry keyboard, the boot and loading
  screens, and the track select cards and photos of every track and arena are drawn from
  redrawn 8x images. The remaining 2D art is filter-upscaled. Images are matched by the hash of
  what the game uploads to video memory, so they follow the game's own animation, palette fades
  and blending.

| Loading screen | Track select |
|---|---|
| ![Race loading screen](docs/screenshots/loading.jpg) | ![Track select](docs/screenshots/track_select.jpg) |

![Red Pike arena: redrawn start lights](docs/screenshots/arena_start.jpg)

---

## Controls and controllers

- **Pads:** Xbox (XInput) pads, and the DualSense, DualSense Edge and DualShock 4, read directly
  over USB or Bluetooth with no Steam Input or DS4Windows needed. Keyboard works too.
- **Analogue driving:** by default the game is told a **NeGcon** is plugged in, so steering is
  analogue. The game itself reads throttle and brake as on/off (even from a NeGcon), so a hook
  on the player's controls scales the engine and brake force by how far the trigger is pulled:
  true analogue throttle and brake. Choose **Digital pad** in the launcher for the original pad
  controls.
- **Vibration** (`vibration=`, percent): rumble from impacts (damage taken), scrapes (sudden
  speed loss) and a light engine buzz with speed. Off while paused or in the pits.
- **DualSense adaptive triggers** (`trigger_effects=1`): throttle resistance grows with speed,
  the brake is firm, and both triggers kick back on impacts. The light bar goes from green to
  red with damage.
- **Button prompts** (`prompts=auto / xbox / playstation`): the game's controller glyphs show
  A / B / X / Y or the PlayStation symbols, for both controller modes. *Auto* follows the pad
  you used last. The Controller screen's 3D pad model is replaced by a picture of an Xbox pad
  or a DualSense to match.
- **Look back:** hold the right stick (click it or pull it down), or **V**, while racing to turn
  the camera round. It works in every camera mode.
- **Remapping:** every binding is in `dd2recomp.ini` under `[input]` (**Edit controls...** in the
  launcher opens it). Each action takes a list of `pad.*` and `key.*` sources joined with `|`,
  for example `throttle=pad.rt|key.Z`. Dead zones, the steering curve and the steering range are
  set there too.

**Default controls (NeGcon mode)**

| Action | Pad | Keyboard |
|---|---|---|
| Steer | Left stick | Left / Right |
| Accelerate (analogue) | Right trigger (A in menus) | Z |
| Brake / reverse (analogue) | Left trigger | X |
| NeGcon A / B / L / R buttons | Y or X / B / LB / RB | A / S / C / D |
| Look back | Right stick click or down | V |
| Start / pause | Start / Menu / Options | Enter |
| In-game settings menu | View / Back / Create | Esc or F1 |

In menus the face buttons follow the prompts: A / Cross selects, Y / Triangle goes back.

---

## Gameplay options

These are changed from the in-game settings menu (and in `dd2recomp.ini`):

- **AI difficulty** (`ai_difficulty=0/1/2`): *Medium* is the game's own. *Easy* scales the
  computer drivers' throttle to 80% (about 12% slower over a race). *Hard* raises it to 110% with
  20% more grip (about 5% faster; their own corner speeds cap the rest).
- **AI catch-up** (`catch_up=0/1/2`, experimental): keeps Wrecking Racing races close. A computer driver ahead of you
  eases off the throttle, one behind pushes harder (more throttle and more grip). The effect grows
  with the gap, and a car that stays away from you keeps building it up until it is back near you,
  so a steady gap still closes. *Mild*: starts about a second away, up to 20% either way, full
  after 20 seconds away. *Strong*: starts under half a second away, up to 35% either way, full
  after 10 seconds away. It works on top of the AI difficulty and applies to Wrecking Racing only:
  Stock Car races and the destruction derby arenas keep the game's own pace. *Off* is the game's
  own behaviour.
- **AI pit stops** (`ai_pits=1`, experimental): on the four tracks with a pit lane (Pine Hills, Chalk Canyon,
  S.C.A. Motorplex and Black Sail Valley), a computer driver pulls into the pits once one of its
  damage arrows would be flashing (a blown radiator at the front, or any other part about to
  go), stops at the box for about four seconds, comes out fully repaired and rejoins the race.
  Each car stops at most once a race, never before lap 2 or on the last lap, and only one car is
  in the pit lane at a time. *Off* is the game's own behaviour (only you can pit).
- **Pit stop repair** (`auto_repair=1`): driving into the pits repairs every damage zone at once
  and leaves straight away, instead of the repair menu. As in the original game, Wrecking Racing
  allows one pit stop a race and Stock Car any number. The game starts your stop from markers in
  the pit lane that a fast car could skip, driving straight through; the recomp now catches that
  and starts the stop anyway.
- **Chalk Canyon sand** (`sand_grip=1`): the sand below Chalk Canyon's first jump gives a car
  a quarter of its road grip and half its drive, so a car that misses the jump or crashes there
  can stay stuck for good (computer drivers too). *Firmer* gives the sand in that one place
  three quarters of the road grip and full drive; it still slides more than the road, but you can
  drive out. Sand elsewhere is unchanged. *Original* is the game's own behaviour.
- **Autosave** (`autosave=1`): after each championship race, once the results have settled, the
  progress is written to the memory card as the game's own save file *AUTOSAVE*. Load it with the
  game's Memory Card Manager. The card is backed up to `card1.mcd.bak` on the first autosave of
  each session.
- **Speed units**, **opponent car detail**, **vibration**, **adaptive triggers** and **button
  prompts**, as above.

---

## In-game settings menu

Press **Esc** or **F1** (or the pad's View / Back / Create button) at any time. The game pauses,
and the settings take effect at once and are saved when the menu closes. **Exit Game** quits to
the desktop after a confirmation.

![The in-game settings menu](docs/screenshots/settings_menu.jpg)

---

## Updates

The launcher checks GitHub for a newer release when it opens. Turn this off on the
**System** tab, or press **Check now** to check by hand. Nothing is downloaded until you press
**Download and install**. The new setup is then fetched over HTTPS, its size and the SHA-256
checksum published with the release are checked, and it installs over your copy. Then the game
starts again. Your settings, saves and screenshots are kept.

Running a newer setup by hand does the same. A copy that wasn't installed with the setup (a
build folder or a portable copy) gets a link to the release page instead.

Started from RecompLauncher (`RECOMPLAUNCHER=1`), the game never checks for or installs updates
itself: the System tab says RecompLauncher keeps it up to date.

---

## Keys and command line

| Key | Action |
|---|---|
| F11 | Window / borderless fullscreen |
| F12 | Screenshot (into `screenshots\`) |
| Tab (hold) | Fast-forward |
| V (hold) | Look back |
| Esc / F1 | In-game settings menu |

| Option | Effect |
|---|---|
| `--launcher` | Show the launcher even if it's turned off |
| `--disc <file.cue\|file.chd>` | Start this disc image straight away (skips the launcher) |
| `--data <folder>` | Keep the settings, saves, screenshots and log in this folder instead of the working directory (also taken from `RECOMPLAUNCHER_DATA`) |
| `--skip-fmv` / `--play-fmv` | Skip or play the intro and ending movies |
| `--no-widescreen`, `--no-pgxp`, `--no-filter`, `--no-full-track` | Turn an enhancement off for this run |
| `--record-wav out.wav` | Write the audio output to a WAV file |

---

## Settings file reference

`dd2recomp.ini` is written with defaults and comments on first start. The main keys:

| Section | Key | Default | Meaning |
|---|---|---|---|
| `[game]` | `disc` | | Path of the `.cue` or `.chd` file |
| | `skip_intro` | 0 | 1 = skip the intro movie |
| | `ai_difficulty` | 1 | 0 Easy, 1 Medium (the game's own), 2 Hard |
| | `catch_up` | 1 | Experimental AI catch-up in Wrecking Racing: 0 Off (the game's own), 1 Mild, 2 Strong |
| | `ai_pits` | 1 | Experimental: computer drivers with a flashing damage arrow make one pit stop per race |
| | `auto_repair` | 0 | 1 = a pit stop repairs the whole car at once |
| | `sand_grip` | 1 | 1 = firmer sand at Chalk Canyon's first jump, 0 = the game's own |
| | `autosave` | 1 | Championship progress saved after each race |
| | `speed_units` | kph | `kph` or `mph` |
| `[launcher]` | `show` | 1 | Show the launcher at startup |
| `[video]` | `render_width` / `render_height` | 2560 / 1440 | Internal resolution |
| | `window_width` / `window_height` | 0 | Window size, 0 = fit to the monitor |
| | `fullscreen` | 0 | Borderless fullscreen |
| | `widescreen` | 1 | 16:9 field of view |
| | `hud` | 1 | Widescreen HUD: 0 stretched, 1 centred 4:3, 2 pulled to the edges |
| | `hud_style` | 1 | 1 HD race HUD, 0 original artwork |
| | `menu_style` | 1 | 1 HD menu text, 0 original font |
| | `menu_art` | 1 | HD artwork from the `hd` folder |
| | `pgxp` | 1 | Geometry correction |
| | `texture_filter` | 1 | Bilinear textures on 3D scenery |
| | `full_track` | 1 | Draw the whole track |
| | `draw_distance` | 2.0 | With `full_track=0`: far clip multiplier |
| | `full_detail_cars` | 1 | Full-detail opponent models at any distance |
| | `hd_sky` | 1 | HD sky panoramas in races |
| `[input]` | `controller` | negcon | `negcon` (analogue) or `digital` |
| | `vibration` | 100 | Rumble strength, percent |
| | `trigger_effects` | 1 | DualSense adaptive triggers |
| | `prompts` | auto | `auto`, `xbox` or `playstation` |
| | bindings | | `steer`, `throttle`, `brake`, `look_back`, ... (see the file) |
| `[update]` | `check` | 1 | Check for updates when the launcher opens |

---

## Where things are

Everything lives in the install folder (by default `%LOCALAPPDATA%\Programs\DD2 Recomp`):

| Path | Contents |
|---|---|
| `dd2recomp.exe` | The game and launcher |
| `dd2recomp.ini` | All settings and controller bindings |
| `saves\card1.mcd` | Memory card 1: a standard raw `.mcd`, compatible with emulators |
| `screenshots\` | F12 screenshots |
| `hd\` | The HD artwork and skies |
| `dd2recomp.log` | Log of the last run |

Updates and the uninstaller leave the settings, saves and screenshots alone.

With `--data <folder>` (or under RecompLauncher, its `recompdata` folder) the ini, `saves\`,
`screenshots\` and the log go there instead; the program and `hd\` stay where they are.

---

## Building from source

Requirements: Python 3.12 (with numpy and Pillow for the HD artwork tools), CMake, Ninja and
clang (MinGW target).

```
py tools/setup.py "path/to/Destruction Derby 2 (USA, Canada).cue"
cmake -G Ninja -B build/bin -DCMAKE_BUILD_TYPE=Release
ninja -C build/bin
build/bin/dd2recomp.exe
```

`tools/setup.py` extracts your disc, checks that it's the NTSC-U release, and runs the
recompiler (`recomp/`), which writes the C sources to `build/gen`. Everything derived from the
disc stays in `build/`, which is never committed.

### HD artwork

The redrawn front-end artwork is generated from your own disc, like the code:

1. **Capture:** run the game with `DD2_HDDUMP=1` set and visit the screens you want (main menu,
   its sub-menus, a race loading screen). Every image the game draws on a 2D screen is written
   to `hd_dump/` (in the working directory) under the hash of its VRAM upload; race textures are
   skipped.
   ```
   $env:DD2_HDDUMP = 1
   build/bin/dd2recomp.exe
   ```
2. **Draw:** `py tools/hd_art.py hd_dump build/bin/hd` (about a minute). Every asset is drawn
   new at 8x rather than enlarged: procedural concrete for the backdrop (lit like the original
   wall), chrome domes in their sockets with vector icons engraved into them, the title logo as
   fresh lettering with speed lines and debris, the loading screen, the carved "DD2" banner, the
   selection rings, the pad glyphs, and (`tools/hd_tracks.py`) all seven track and four arena
   logo cards plus their photos. With `--shots <folder>` holding an HD screenshot of each track
   (2000x1125, named `pine_hills`, `chalk_canyon`, `motorplex`, `ccr`, `black_sail`,
   `liberty_city`, `ultimate`; .webp/.png), each photo is cut from its screenshot below the HUD
   with the player's car painted out; without one, a painted scene is used. Better still,
   `py tools/hd_scenes.py build/track_renders` (about 15 minutes on all cores) rebuilds every
   track as a small 3D scene laid out after those screenshots and ray-marches it with modern
   lighting (sun and soft shadows, sky light, haze, clouds, bloom, filmic tone curve); pass
   `--renders build/track_renders` to `hd_art.py` to use those photos (the arena photos exist
   only as renders). `py tools/hd_sky.py build/bin/hd` draws the race skies (`sky_<track>.png`,
   ~10 s each). The wall and the loading screen are drawn wider than the screen:
   `<hash>_l.png` / `<hash>_r.png` hold the strips past the left / right edge, which the runtime
   draws into the side bars of a 16:9 window. The dump only supplies sizes, socket positions and
   the wall's overall light. It also writes `refmean.txt`, the palette mean each image stands
   for, which the runtime uses to follow palette fades. Everything else that was dumped and has
   no redraw (memory card and car select pieces, small labels) is enlarged with the filtering
   upscaler of `tools/hd_redraw.py` (`--no-upscale` skips that). The controller glyphs also get
   `<hash>@xbox.png` versions, used when button prompts are set to Xbox. Visit the screens you
   want covered while dumping: each track's loading card is only dumped once that track loads,
   and the memory card, CD player, information and configuration screens only once opened.
3. **Play:** the `hd` folder next to the exe is loaded at startup.

Any PNG named `<hash16>.png` (or `<hash16>_<palette8>.png`) in `hd` replaces that image, at any
size, so hand-painted or externally upscaled versions can be dropped in over the generated
ones. `DD2_HDLOG=1` logs every upload and where each image is drawn.

### Releases

The version is `project(dd2recomp VERSION x.y.z)` in `CMakeLists.txt`; the update source is the
`DD2_UPDATE_REPO` cache variable (`owner/name`, default `Stormy1701/dd2enhanced`).
`tools/release.ps1` makes a clean Release build in `build/release`, stages it with
`installer/README.txt` and the `hd` folder (`-NoHd` leaves it out) in `build/stage`, and
compiles the Inno Setup 6 installer `build/dist/dd2recomp-<version>-setup.exe` (+ `.sha256`),
and packs the same folder as `build/dist/dd2recomp-<version>-Windows-x64.zip`, with
[`recomplauncher.json`](recomplauncher.json) at the top for RecompLauncher.
`-Publish` creates the GitHub release `v<version>` with `gh` (`-Draft`, `-Notes file.md`). The
icon is drawn by `tools/make_icon.py`.

---

## How it works

The game's code is translated ahead of time from MIPS to C, function by function, and compiled
into a native executable, together with a hardware layer that stands in for the PlayStation:

| Part | State |
|---|---|
| Code | Main executable, the FRONTEND / RESULTS / GENERAL overlays and the FMV player executables recompiled |
| CPU / GTE | Recompiled code dispatched by address (overlays included); the GTE (geometry engine) emulated, with sub-pixel precision for geometry correction |
| GPU | Direct3D 11 renderer drawing into a scaled VRAM target (8x6 for 2560 x 1440); a software renderer for headless tests |
| Audio | 24-voice SPU (ADPCM, ADSR, noise, pitch modulation) and CD-DA music with drive attenuation; no reverb or XA music yet |
| Movies | The intro and ending play natively from the disc (the game's own bitstream decoder plus MDEC, 24-bit, XA audio); Start / Cross skips |
| Memory card | Slot 1 is `saves/card1.mcd`; slot 2 is empty |
| Enhancements | Hooks wrap specific game functions (zone streaming, object drawing, the player's and AI's controls, the camera, the HUD speed, the pit menu) to add the features above |

Reverse-engineering notes: [docs/REVERSING.md](docs/REVERSING.md).
