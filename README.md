# RomMDownloader for R36S (dArkOS)

SDL2 app for the R36S handheld (dArkOS / EMUELEC) that browses a [RomM](https://github.com/rommapp/romm)
server, shows its platforms and ROMs with cover art, and downloads ROMs straight into the
right folder on the console's SD card(s).

## Features
- Platform grid (only platforms that actually contain ROMs) with search & client-side filtering
- ROM grid with cover art cached to disk (`cache/covers/`), "[OK]" marker for already-downloaded files
- Downloads run in a worker thread with a live progress bar; zip archives are extracted into the
  correct platform folder (stripping any `roms/` prefix)
- Reads `es_systems.cfg` so ROMs land exactly where EmulationStation scans them
- Supports the second SD card mount (`/roms` = SD1, `/roms2` = SD2) — pick the active card in Settings
- Settings screen with an on-screen keyboard for server URL / API token; config persists to `romm.cfg`
- Bundled libs + fonts (PortMaster-style packaging), no installs needed on the device
- Light/dark theme switch in Settings (warm Material-3-style palette); Space Grotesk /
  Commissioner / Space Mono fonts bundled under OFL

## Controls
| Button | Action |
|---|---|
| D-pad / stick | navigate (library: up/down = ROM, left/right = platform rail) |
| A | library: download ROM · platforms: open · settings: edit/toggle row · keyboard: type |
| B | back (library → platforms; keyboard: accept & back) |
| X | library: toggle "hide owned" · platforms: refresh · keyboard: backspace |
| Y | library: search · platforms/settings: open settings |
| L / R | library: page ROM list by 8 · settings: cycle value (SD card, theme) |
| Select | cancel the active download |
| Start | quit |

## Building (cross-compile on any Linux x86_64 box)
```sh
tools/fetch-sysroot.sh   # downloads Debian bullseye arm64 packages into sysroot/ + debs/
tools/build.sh           # builds src/main.cpp and assembles package/RomMDownloader.zip
```
The sysroot targets Debian bullseye arm64 to match dArkOS. All runtime libraries
(SDL2, SDL2_image, SDL2_ttf, curl, freetype, alsa, X11, ...) are bundled into
`package/RomMDownloader/lib/` with `$ORIGIN` rpath, so the package is self-contained.

## Installing on the device
Copy `package/RomMDownloader.zip` (or the folder) into the ports directory on the SD card
(PortMaster layout, typically `/roms/ports/`) and launch it from EmulationStation.
First run: press Y (settings) to point it at your RomM server and choose SD1/SD2, or edit
`romm.cfg` next to the binary. Environment variables `ROMM_SERVER`, `ROMM_TOKEN`,
`ROMM_BASE1`, `ROMM_BASE2` override the config for testing.

## Testing without hardware
```sh
qemu-aarch64 -L sysroot package/RomMDownloader/RomMDownloader
# headless screenshot support:
SDL_TEST_SHOT=/tmp/shot.png:8 SDL_VIDEODRIVER=dummy \
  qemu-aarch64 -L sysroot package/RomMDownloader/RomMDownloader
```

## TODO
1. Rom uploads
2. ~~Better theming~~
3. Save game backups

## Layout
- `src/main.cpp` — the app (single file, SDL2 + libcurl, tiny JSON parser + zip reader)
- `src/json.hpp`, `src/zip.hpp` — minimal JSON parser and zip extractor (zlib)
- `tools/fetch-sysroot.sh` — fetch + extract the bullseye arm64 sysroot
- `tools/build.sh` — compile, strip, bundle libs/fonts, emit PortMaster-style zip
- `assets/fonts/` — bundled OFL fonts (Space Grotesk, Commissioner, Space Mono)
- `reference code/` — ThemeGallery app used as packaging reference
