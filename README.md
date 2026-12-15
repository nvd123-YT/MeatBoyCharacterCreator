# MeatBoyCharacterCreator

A small character/skin creator for **Super Meat Boy** (Switch), companion to
[ReMeat](https://github.com/nvd123-YT/ReMeat). It edits a character's texture
atlas from your own game dump and exports it as a mod pack the recompiled game
loads through its loose-RomFS overlay (`mods/`) — no game files are shipped
with this tool; bring your own dump.

## What it does

Super Meat Boy characters are texture atlases (`.tp` files: a 21-byte header
plus a PNG). The creator loads one, lets you repaint it, and writes it back in
the same format:

- **Pick** a source color, then **Swap** recolors everything matching it
  (the classic palette-swap skin workflow)
- **Bucket** flood-fill, **Brush** painting, **Hue** region shifting
- Color swatches + eyedropper, tolerance (`[` / `]`) and brush size (`,` / `.`)
- Undo (`Ctrl+Z` / `U`), mouse-wheel zoom, right-drag pan
- Prev/next character with `F2` / `F3`, or drag & drop any `.tp` file onto
  the window

## Installing a skin into the game

Two ways, both produce the same mod pack
(`MeatBoyCreator-<character>/gamedata_files/pc/Animations/<character>.tp`):

- **Install to game mods** (`I` key or the button): finds your ReMeat install
  automatically — it checks the usual spots (the extracted dump this `.tp`
  came from, `~/Projects/ReMeat/dist/...`, `/Applications/ReMeat.app`, and
  walks `~/Library/Application Support/RecompLauncher`) for a
  `SuperMeatBoy_data` folder (verified by `exefs/main.npdm`) and installs into
  every one it finds. Override with `MEATBOY_DATA=/path/to/SuperMeatBoy_data`.
- **Export mod pack** (`Ctrl+S`): writes `./MeatBoyCreator-<character>/` in the
  current folder; copy that folder into the game's `SuperMeatBoy_data/mods/`
  (or the `mods/` folder next to the game exe).

Launch ReMeat and your skin is in — characters keep their original animations
and hitboxes, only the pixels changed.

## Finding (or extracting) your game

On startup the creator searches for an extracted game (a `romfs/` containing
`gamedata_files/pc/Animations/meatboyanim.tp`): the `ROMFS` env var, the
creator's own extraction folder, the usual dev/install locations, and by
walking your RecompLauncher folder. If none is found, press **E**
("Extract dump...") — it asks for your `.nsp`/`.xci`/`.nup` dump and
`prod.keys` (skipped for `.nup`) and extracts with the bundled
`tools/setup.py` + `hactool` + `zstd` into
`~/Library/Application Support/MeatBoyCharacterCreator/extracted/`.
**G** re-runs the search at any time. **Install** auto-finds your ReMeat
`SuperMeatBoy_data` folder(s) the same way (or set `MEATBOY_DATA`).

Click the character name at the top to choose **which character to replace**
(all 34 atlases), or cycle with `F2`/`F3`.

## Character stats & abilities (.props)

Each character also has a `CharProps/<character>.props` file: a fixed struct
of 91 floats (jump velocity, gravities, run speed, fall cap, per-state
ability parameters…). The props panel under the atlas edits them (click a
field, then −/+ or Left/Right; wheel/PgUp/PgDn scrolls all 91). Field names
for 0–10 are inferred from cross-character comparison (field 0 = run speed —
RunMan spikes there; 1 = jump velocity; 7 = max fall speed…), the rest are
grouped as state slots.

Abilities live in the later fields, so the panel has grafting presets that
copy a donor character's ability fields into the current one:

- **Double jump (Kid)** — fields 3, 29, 38: the fields Kid *and* Ogmo share
  against Meat Boy/Bandage Girl (both are the double-jump characters)
- **Tim rewind** — Tim's distinctive flag fields (26, 28, 30, 34, 36, 38, 40…)
- **Copy stats from…** (`C`) — copies a donor character's whole stat block;
  press repeatedly to cycle donors (also the fallback if a preset misses)

Edited `.props` travel with the atlas in the exported/installed mod pack.

## Running it

It looks for `meatboyanim.tp` in a few known dump locations on startup; pass
any `.tp` path as the first argument to load a different atlas:
`MeatBoyCharacterCreator.app/Contents/MacOS/MeatBoyCharacterCreator /path/to/character.tp`

## Building (macOS)

Needs SDL2 (`brew install sdl2`, or `SDL2_PREFIX=/path/to/sdl2-install`):

```sh
./build.sh
open MeatBoyCharacterCreator.app
```

Font rendering uses the public-domain `font8x8.h` bitmap font.
