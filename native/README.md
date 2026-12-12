# DTS Skinner native (Tribes 1 DTS, Windows and Linux)

One executable, `skinner.exe`, built with Cosmopolitan (cosmocc 3.9.2), for both Windows and Linux. It opens its own
window (Win32 + OpenGL on Windows; X11 or the framebuffer, with the built-in software renderer, on Linux, see
[Linux](#linux)),
draws its own UI, and needs no browser, server, Python or runtime. Models, textures, settings and exports stay outside it.

| ![Raindance in the map view, on Linux (X11)](../docs/screenshots/native-linux-map.jpg) | ![The disc launcher's sequences, sounds and textures, on Linux (X11)](../docs/screenshots/native-linux-model.jpg) |
|:---:|:---:|
| A map: Raindance, with its sky, rain and haze | A model: the disc launcher's sequences, sounds and textures |

Both are the Linux build in an X11 window; on Windows it looks the same.

What it does today, for Tribes 1 `.dts` shapes and `.dis` interiors:

- **Library:** choose a folder once ("Choose library"), such as a Tribes `base` folder. It is searched recursively for
  `.dts`, `.dis`, `.png`, `.jpg` and `.dds` files, including those inside `.zip` volumes and classic `.vol` (PVOL)
  volumes, so both a 1.40 install and a stock 1.11 install work as they are. Models are listed in the web app's order
  (`model_sort_key`), with its families: "Custom map buildings" for the interiors the shipped receipts name
  (`static/t1-buildings`), the shipped T1 families, overlaid by your own from the shared data folder's
  `model-families.json`. A mission's numbered copy of an interior (`X.2.dis`) is listed only when there is no `X.dis`.
  The team pairs the receipts merged (identical geometry: `be_rig` and `ds_rig` as `rig`, six in all) are listed once
  under the neutral name, opening the BE file; the DS textures stay in the texture browser. Search by name or family, filter by family, and step with
  Previous/Next or the Up/Down keys.
- **Families:** type a family name, then Move open model or Move all listed (every model in the list; asks first);
  an empty name puts them back in their imported family. Rename family or Delete family act on the family chosen in
  the Family drop-down (your own families only; Delete asks first). Buttons explain themselves in a tooltip. Written to `model-families.json` as the web app writes it (`tools/model_data.py`).
- **Viewer:** shows a model the way the Skinner viewer does: the same preview pose (`tools/export_model.py`), or an
  interior's largest detail level (`tools/export_interior.py`, its `.dml`/`.dig` read beside it or from the library), unlit by
  default, 4x MSAA where the driver offers it, nearest/repeat textures, alpha-blended slots drawn after opaque ones (back faces, then front faces, as three.js does), magenta for missing textures, grey for
  empty slots, the viewer's framing and OrbitControls drag/wheel/right-drag. Slot textures are found beside the model,
  then anywhere in the library.
- **Classic bitmaps:** a 1.11 install's textures are 8-bit `.bmp` (PBMP or Windows) found where a slot names `.png`.
  They are decoded as `tools/import_t1_map.py` does, with the install's own `.ppl` palette sets: the set of the bitmap's
  own world first (`lushWorld.vol` -> `lush.*.ppl`), then the first set by name, then the shared ids in
  `tools/t1_shared_palettes.bin`. Shapes keep the colour key (index 0 clear, or the palette's alpha for translucent
  bitmaps); interiors are opaque. Volume members packed with run-length or LZH are unpacked as the map importer
  unpacks them (`RenegadesMod/scripts.vol` packs all 77 of its scripts with LZH); a member of any other packing is
  skipped and counted in the library note.
- **View tab:** Light (the viewer's 0.6 ambient + 0.8 directional light, per pixel through a GLSL 1.10 shader, per
  vertex where there is none), Wire, Turntable; the seven camera views (Perspective, Front, Back, Left, Right, Top,
  Bottom) and Frame (F); field of view (slider, typed, or -/+ by 5, 20-110); background (typed `#rrggbb`, or Pick...
  for the Windows colour dialog); the model's rotate buttons (90 degrees about X, Y or Z), its position (typed, or -/+ by
  the step) with Reset rot / Reset pos; Save PNG of the 3D view; Reset all. Rotation and position are view only (the
  GLB is unchanged, as in the web app) and are kept per model in the settings file.
- **Walk / fly** (Walk button or Shift+`): the mouse looks around, WASD or the arrows move, E/Q go up and down, Shift
  is 4x and Alt 0.2x speed, the wheel changes the speed (x1.2 a notch); Esc, Enter or Shift+` ends it. Level keeps
  movement horizontal, Fly follows the view. The speed box sets units per second (default 5).
- **Fullscreen** (View tab or F11): the 3D view alone over the whole monitor; F11 or Esc leaves.
- **Texture browser (Tex tab):** thumbnails of every texture in the library, searched by file name and by your tags
  (every term must match). Pick one, optionally turn or flip it as a copy (L90, R90, FlH, FlV, Clr; the selected
  thumbnail shows the result), and Apply it to the selected slot, or Save the copy as a PNG. You can also choose an
  image file or drop one on the window, and reset a slot.
- **Find tab:** the web app's size and hue search: width and height ranges (whole pixels, min <= max), Similar size
  (within the tolerance, 16 px by default) and Similar hue (within 0-180 degrees, 20 by default; neutral textures match
  neutral ones) from the selected texture, and Clear search filters. Size and hue are measured as
  `tools/texture_workshop.py` does (the first size or hue search reads them all, on up to 4 threads: about 0.2 s for
  4,200 textures). The
  selected texture's tags can be edited here (comma separated) and are saved to `texture-tags.json` as the web app
  saves them.
- **Playback:** a shape with sequences gets a strip over the view: pick a sequence (baked as the GLB export bakes it),
  play/pause, restart, speed 0.25-2x, a timeline to scrub. A weapon's sequence plays the sound the game's scripts wire
  to that state (activation, fire, reload, ready; spin takes ready's, else spin-up's), looping where its sound profile
  loops, from the library's own .wav or .ogg files: base's scripts, then the model's own mod folder's. Sound on/off and
  volume sit at the strip's end. Sound goes out through winmm's waveOut, loaded when first needed. A weapon's
  activation and fire carry on as the game's image states do (its scripts' weaponType): the disc launcher goes on to
  reload, then spin with its looping hum; most weapons go from fire to reload, then spin when they have one; the
  chaingun stops. Any other sequence picked plays alone.
- **Info tab:** the model's geometry, its sequences with their sounds, and its texture inventory (each texture once,
  missing ones marked).
- **Undo/redo** (buttons, Ctrl+Z, Ctrl+Y or Ctrl+Shift+Z): model choices, slot changes, texture copy transforms, view
  settings, model rotation/position, texture filters, tag edits and walks, 100 steps; each step also restores the
  camera, as the web app's does. Family edits are not recorded (nor are they in the web app).
- **Text boxes** take any Unicode text (non-ASCII characters drawn with a system font) and Ctrl+V pastes.
- **Export:** GLB the way `app.py` does for T1 (an interior: one static mesh, as the web app exports it): every DTS sequence baked as a morph-target clip
  (`tools/animate_t1.py`, `tools/glb_exporter.py`), with the current slot textures, turned and flipped as applied. OBJ:
  a ZIP of OBJ, MTL, README and textures as `tools/obj_exporter.py` writes it (entries deflated, as its `ZIP_DEFLATED`).
- **Shared data files:** tags and families are read fresh from disk before each edit and written through a temporary
  file and a rename, in Python's layout (`json.dump` indent 2, CRLF), so edits made in the web app meanwhile survive.
  Other games' entries are kept as they are; a file that does not parse is left untouched and the edit refused.
- **Loading:** the library scan uses the Windows directory listing's own file types (a stock Tribes folder: under
  0.1 s; an RPG install with five mods, 560 maps and 2986 models: 0.2 s; a folder of 90,000 files: about 3.5 s), and zip volumes stay open while the app runs (they can still be
  replaced or deleted). A step still running after 0.25 s, such as scanning a big folder, shows a progress screen and
  keeps the window responding; a close meanwhile takes effect when it ends.
- **Settings** (library folder, last model, thumbnail size, background, FOV, each model's rotation and position) live
  in `%LOCALAPPDATA%\DTS-Skinner\native-settings.ini` (`~/DTS-Skinner/native-settings.ini` on Linux), beside the web
  app's data folder, never inside it.

## Build

From a POSIX shell (Git Bash on Windows):

    COSMOCC=/path/to/cosmopolitan/.cosmocc/3.9.2 sh native/build.sh
    COSMOCC=/path/to/cosmocc COSMO_SRC=/path/to/cosmopolitan sh native/build.sh

The build needs a Cosmopolitan source tree (`COSMO_SRC`, by default two folders above `COSMOCC`, as in a Cosmopolitan
checkout's `.cosmocc/3.9.2`): image reading and writing, and .ogg sound decoding, use Cosmopolitan's own stb
(`third_party/stb/stb_image.c`, `stb_image_write.c`, `stb_vorbis.c`, and `dsp/core/dct.c` for its JPEG writer), which
cosmocc does not ship. Without `COSMOCC`, cosmocc
3.9.2 is downloaded into `native/.cosmocc`.

Output: `native/o/skinner.exe`. The build compiles `native/src` and those three Cosmopolitan files, and embeds
`static/t1-families.json`, the interior names from `static/t1-buildings/*.json` and `tools/t1_shared_palettes.bin`;
it then raises the PE stack reserve to 8 MiB (`scripts/pe-stack.sh`), because Cosmopolitan's 64 KiB default makes
OpenGL driver threads overflow.

## Use

    skinner.exe [model.dts] [--library DIR] [--textures DIR] [--slot N=image]... [--view WxH] [--settings FILE]
    skinner.exe --export-glb out.glb model.dts|.dis [--library DIR] [--textures DIR] [--slot N=image]... [--xform N=90xy]...
                                                       (no window, no settings; --xform: slot N's turn 0/90/180/270, flips)
    skinner.exe --export-obj out.zip model.dts|.dis [--library DIR] [--textures DIR] [--slot N=image]... [--xform N=90xy]...
    skinner.exe --list DIR [--meta]                     (print the library scan; --meta adds each texture's size and hue)
    skinner.exe --selftest OUTDIR model.dts [--slot N=image]... [--view WxH]
    skinner.exe --selftest OUTDIR [--library DIR] [--settings FILE]
    skinner.exe mission.mis                             (open a Tribes 1 mission as a map)
    skinner.exe --map-dump mission.mis [--library BASE] [--lists LIBRARY] [--tiles OUTDIR]
                                                        (no window: volumes, placed objects, views, warnings,
                                                         terrain size and array CRCs, terrain slots, the sun,
                                                         each building's lightmap size and CRCs, its light
                                                         animation, the haze, sky, stars, planets, lens flare
                                                         bitmaps, weather, building shelters, point lights,
                                                         spin and power clips, RPG zones, NPCs)
    skinner.exe --selftest OUTDIR mission.mis
    skinner.exe --extract VOLUME-OR-ZIP OUTDIR          (no window: every member as read, into OUTDIR)

The library's Maps button lists its `.mis` files, loose or inside a zip (a downloaded map pack or zipped install),
as "name · type", the type being the `$MDESC::Type` of the `.dsc` beside it, as the web Maps page labels them
(`tools/import_t1_map.py`). In a library with more than one mod folder (the folder that holds `missions/`: `base`,
`DeltaAirForce`; for a zip, the zip's name) the folder follows. Search by name, type or
folder, filter by folder, and pick or step with
Previous/Next to open one (in a map the arrow keys move the camera, so Up/Down do not step). Models switches back; each list keeps its own search and filter. `--list`
prints them as `MIS` lines (name, folder, file, type).

A mission (the Maps list, Open, a drop, or the command line) shows its objects in place, read from the mission's install: the
nearest folder above it holding `base/` (the status says when there is none, and only the mission's own folders are
searched). A mission inside a zip (`--map-dump "pack.zip|missions/X.mis"`; the web importer reads loose missions
only) takes the zip's files beside it first (its own `.ted` terrain and volumes, read from the zip in memory), then
the nearest `base/` above the zip, else the one above the library folder, else none (only the zip's own files).
Drag to look, W/S/A/D to move, Space/Shift up and down, the wheel for
speed, 1-9 for the observer views, as the web Maps page. The panel has the page's FOV box (horizontal, 30-110;
typed, taken on Enter or when the box loses focus, or stepped by 5), Invert X and Y for the look, and Reset view (the first view at speed 40); these, Fog and Lights are kept
in the settings for the next maps, as the page keeps them. The terrain repeats as the page draws it, with its baked
light. Buildings carry lightmaps baked as the importer bakes them (the mission's relit instance, else the building's
own lighting plus the sun); lights the game animates change as the game runs them, 67 ms at a time (the panel's
Lights button holds them). Shapes, and buildings without a lightmap, take the mission's sun and ambient, per vertex;
a shape's unshaded, transparent and translucent materials draw unlit, and a translucent one with an additive bitmap
adds itself (the page does that only for shapes it converted into a pack). Lightmaps need GL 1.3 multitexture;
without it buildings are sun-lit. The mission's sky (its dome panels, or its colour), stars and planets draw behind
everything; the DarkStar haze fades the world into the haze colour out to the visible distance (the Fog button turns
it off and moves the far edge out). Point lights and item glows light shapes per vertex and buildings and terrain per
pixel, as the page does, at most 64; items that rotate spin, and powered shapes run their power animation. As in the
game, a camera inside a building, in a room whose BSP leaf sees none of the building's box faces, draws only that
building and the objects wholly inside its box: no terrain, sky or neighbouring buildings poking through the walls.

Notes, the button at the view's lower right, opens the web app's note box for the open model or map. A note is saved
when the box loses focus (a click elsewhere, Esc, another model or map, or closing the app; the page also saves after
a pause in typing), to the shared `notes.json` with the same page and subject as the web app (`models/t1` and the
model's library name, `/maps/t1/` and the map's id), so either app shows it. An emptied note is removed. The box
types and deletes at the end only (no caret to move or text to select), and a long note shows its last lines.

A planet that asks for a lens flare gets the page's: `lensflare.dml`'s six bitmaps, eleven times over, strung from the sun through
the view's centre and a wash of the sun's colour, fading as the sun leaves the centre, gone while a placed object or
the terrain stands in front. The mission's rain or snow (its first `Snowfall`, when it shows) falls in a box around
the camera as on the page: rain 2048 grey streaks x intensity, snow 1024 white flakes, drifting with its wind and
taking the haze. Buildings keep it out as in the game: inside one, nothing falls in a room that sees none of the
building's box faces, and elsewhere only from the way out the camera looks toward.

The panel's Sky, Weather and Terrain lists are the page's, from Tribes 1 alone and from the library's own files (no
pack is read). Sky lists each distinct textured sky among the library's missions, loose or in a zip (the page has only
the loose ones it imported; a zipped one is named under its zip), named by its first map; picked,
it shows on its own mission's dome shape, without this map's stars, planets and flare, its haze measured from it as
the page measures it. Weather lists each distinct rain or snow ("Snow 100% · wind 20 20"), and None. Terrain lists
the T1 worlds (lush, desert, ice, mars, mud, alien) other than this map's: each square's stock tile becomes that
world's tile whose corners play the same roles, turned or mirrored when only that fits, else a blend of that world's
ground, as `tools/t1_terrain_sets.py` makes them (matched tiles are the same pixels; blends are within a few levels of
its PIL ones). A pick is kept for the next maps. With no library open there is only the map's own and None. A zipped
mission's sky needs an install above its zip, as opening it does; the volumes it reads from the zip are let go after
it. The scan reads every mission once per library: 0.2 s for the stock maps, 1.1 s for a 523-mission install, 1.4 s
for 2,032 missions in 141 pack zips (no install above them: weathers only). Not here: other games' skies, weathers and terrains, Skinner Sky presets, weather layers and the
Weather settings panel. A sky entry takes its dome shape from its first map in the list (the page's from the first
its scan met, which may be another map with the sky). `--map-dump` prints the map's slots as stock tiles (`J`);
`--lists LIBRARY` adds the lists (`D` skies, `I` weathers), and `--tiles OUTDIR` writes every set's every tile
(`tiles.tsv`, and each blend as a PNG). On a classic install another world's bitmap tiles take that world's own
palette (its day or night one, as the map's); `tools/t1_terrain_sets.py` builds no sets there, so only a PNG install
is compared with it.

An RPG mod's mission places its town bots as the importer does: each `TownBots` group with a marker and a `RACE` is a
`RACE` + `TownBot` shape at the marker, from the mod's scripts: every `.cs` inside the mod folder's volumes and zips
(the RPG mods keep theirs there), then the mod folder's loose `.cs`, `scripts/*.cs` and the missions folder's. A
mission may write a `//` comment after an opening brace (the RPG mods' `rpgmap6` and `RMR`) or put the brace on a
line of its own (Tribal Combat), as the engine allows; `tools/import_t1_map.py` does not read these three yet. The
NPCs button
hides them and any players or AI players, as the page's. The panel also steps through the mission's named zones
(towns, dungeons), putting the eye where players land in each; the web page does not show zones.

`SKINNER_NO_SHADERS=1` also draws maps without the shader: plain linear fog and no point lights.

`SKINNER_SOFTGL=1` draws with the built-in software renderer (`src/softgl.c`) instead of `opengl32.dll`: the GL 1.1
subset the app uses, rasterized on every core (`SKINNER_SOFTGL_THREADS=N` caps it), copied to the window with GDI,
with GL 1.3's second texture unit for building lightmaps. It compiles no GLSL: it draws the map shader itself, in C
(lightmaps, the haze by distance, point lights), and the model view takes its per-vertex light instead of the
per-pixel shader (on average under 1/255 apart). It is meant for machines without a GL driver; on Linux it is always
used.

A model inside a volume is named `volume|member`, as `--list` prints it. `SKINNER_NO_MSAA=1` and
`SKINNER_NO_SHADERS=1` turn those off; for tests, `SKINNER_NO_COMBINE=1` forces the plain GL 1.1 light,
`SKINNER_NO_MULTITEXTURE=1` draws a map's buildings sun-lit as without GL 1.3, and
`SKINNER_TEST_MSAA_FAIL=1` makes the multisample window fail so the plain one is used, and `SKINNER_TEST_VIEW=N`
starts a map self-test from observer view N. `SKINNER_FRAMETIME=S` turns a map self-test into a frame timing: the
window takes focus, and each observer view runs the live frame (tick, 3D view, panels, swap) for S seconds as the app
paces it, then S seconds waiting for the GPU each frame. It prints the frame time, how far the pacing sleep
overshoots, the work per frame and whether the window stayed in front, and saves each view as
`frametime-viewN.png`.

A model self-test opens no sound device. `SKINNER_AUDIO_TEST=1` makes it open one and play muted (zeros), checking
that the device takes the buffers at its pace; `SKINNER_AUDIO_TEST=loud` plays the same sounds out loud, to record or
listen to.

While something moves, frames are paced to a fixed 1/60 s schedule, so a late wake does not delay the frames after it.
The app asks Windows for a 1 ms timer while it runs (`timeBeginPeriod`), so those sleeps are not rounded up to the
default 15.6 ms period.

`--selftest` shows the window without taking focus and drives it through the window's message queue, exiting
non-zero on failure. With a model it saves the 3D view before and after the slot edits, checks an orbit drag and a
wheel zoom, and exports `OUTDIR/export.glb`; then it clicks through the View tab (Light, Wire, X+90) and checks the
camera views, the FOV boxes and slider (one undo step per drag), the background box, undo, a model move (export unchanged), Save PNG, the turntable and Reset
all; then the Info tab, an OBJ export, a walk (mouse look, W, E, the wheel, Esc, undo, Shift+`) and fullscreen, and the
camera view list (it drops over the View tab, whose controls under it take no click). With a
library it types a model search, clicks a result, types a texture search, clicks a thumbnail, applies it, checks undo
and redo and a texture copy transform, scrolls the list; then Similar size and hue, width ranges, a tag edit with undo
and redo, and moving, renaming and deleting a family; steps Next through every model; and rescans with the progress
screen forced on (saved as `busy.png`); then opens a map from the Maps list, and types, saves and empties a note
(`notes-window.png`). Self-tests touch settings
only with `--settings`, and refuse to edit tags, families or notes unless `SKINNER_DATA_DIR` names a scratch folder.

## Linux

The same `skinner.exe` runs on x86-64 Linux; it needs no libraries. A downloaded copy needs `chmod +x` first. Where the system hands `MZ` files to Wine or to
Windows (WSL does), start it through Cosmopolitan's loader: `ape-x86_64.elf skinner.exe ...`. It draws with the
software renderer above, in one of two ways, chosen with `--video` (or `SKINNER_VIDEO`):

- `x11`: an X11 window, speaking the X protocol over the display's socket (no Xlib).
- `fb`: the whole screen of the Linux framebuffer (`/dev/fb0`, or `SKINNER_FB=/dev/fbN`), with keys and the mouse read
  from `/dev/input/event*` (a US layout) and the pointer drawn by the app. It needs read and write access to those
  devices (the `video` and `input` groups, or root), and is meant for a console without a desktop. The console is put
  back in text mode when the app ends or crashes; Ctrl+C or Alt+F4 quits.
- unset (or `auto`): X11 when the display answers, else the framebuffer.

File, folder and colour dialogs use `zenity` or `kdialog` when one is installed (X11 only); without them messages go
to stderr and confirmations answer no. Paste reads the X clipboard itself (up to about 64 KB of text). Shared data and settings live in
`~/DTS-Skinner` (as the web app's `tools/local_data.py` puts them when there is no `LOCALAPPDATA`). On X11 a file
dragged from a file manager onto the window opens as on Windows (the XDND protocol; the first local file of a drop).

With a desktop's sound server running (PipeWire, PulseAudio), sound is piped to its own player, `pacat` (PulseAudio,
or PipeWire's pipewire-pulse), else `pw-cat` (PipeWire alone), so the server mixes and routes it as for any other
program. Without one, or without either player, or when `SKINNER_AUDIO` names a device, sound goes straight to the
kernel's ALSA device (`/dev/snd/pcmCxDyp`, no libasound): the first playback device that is not HDMI, or the one
`SKINNER_AUDIO` names. That needs access to it (the `audio` group) and an unmuted mixer, and the device must take
44.1 kHz 16-bit stereo. Either is held only while something plays. The app prints which it chose (`sound: pacat`).

Characters the VGA font lacks (accents, CJK, symbols) are drawn from the TrueType/OpenType files in
`/usr/share/fonts`, `/usr/local/share/fonts`, `~/.local/share/fonts` and `~/.fonts`, monospaced faces first; with no
font files there they show as `?`.

## Not ported yet

Other games' importers and catalogs, the Sky, Weather and Terrain lists' other games (and weather layers), and
macOS windowing.
A classic bitmap's palette comes from its volume's world, not from the mission that uses it
(only the map importer knows that). Against the 1.40 PNGs of the same names it gives the same colours for every
bitmap in world volumes and nearly all model textures (Entities 772/772, interiors 395/400); editor and HUD bitmaps
(interface, edit, ted volumes) mostly match no palette.

## Third-party code

None is kept in this folder. Everything else comes from Cosmopolitan (ISC):

- cosmocc's libc and libc++, including its zlib (it deflates the OBJ ZIP's entries), and the UI font: the VGA console font in libcosmo
  (`libc/vga/vga-font-default.c`, 8x13, drawn at 1x; the title at 2x).
- Cosmopolitan's stb (`third_party/stb`: stb_image, stb_image_write, stb_vorbis, public domain/MIT, with Cosmopolitan's changes),
  compiled from `COSMO_SRC`. Its inflate also reads deflated `.zip` entries.
- `scripts/download-cosmocc.sh`, from Cosmopolitan.
