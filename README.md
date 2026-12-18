# Valorant Map Cover

> **Download Valorant Map Cover** at [sindruid.com/streamtools/valorant-map-cover](https://sindruid.com/streamtools/valorant-map-cover). This repository is the source code only.

An OBS Studio plugin for Windows 10 and 11 (OBS 32+) that hides Valorant's minimap on stream, so viewers can't use your stream to see where your team is. It shows a clean map (no teammates, no vision cones; you stay) or covers the whole minimap. It finds the minimap by itself and follows it when you resize it in Valorant's settings.

It adds:

- **Valorant Map Cover** (`sindruid_minimap_cover`): a video filter for any source that shows the whole game screen at 16:9: Game Capture, Window Capture (with Client Area on), a Display Capture of the screen Valorant runs full screen on, a capture card or a recording.
- **Tools → Valorant Map Cover: Settings**: a page in your browser with every setting, presets, a live before/after preview and the Update card. The filter's properties open it too.
- A hotkey, **Valorant Map Cover: on / off**, for every cover at once.

## The layers

Each layer has its own strength, from *Off* to 100% in steps of 10%, and they mix freely. The first keeps the map readable for viewers; the other two cover it.

1. **Clean map.** The minimap redrawn from a clean picture of the map, turned, scaled and placed exactly where Valorant draws it: no teammates, no vision cones, no pings. Your own icon shows through (**Show yourself**, on by default), and so do the game's bombsite letters. Until a newly loaded map is placed, the minimap is filled with the game around it instead.
2. **Blend into the game.** The minimap is filled with the colors just outside it. Below 100%, the clean map shows through, blurred.
3. **Your image.** A picture or animated GIF over the minimap: cut to its circle, or fitted inside it, at 50–150% size.

## How it works

Everything runs on the GPU, and nothing waits on it. With the clean map on, it costs about 0.15 ms of GPU time per frame at 1080p, or 0.18 ms with **Show yourself** (on an RX 7600).

- Each frame copies only the area around the minimap (about 530 × 530 px at 1080p).
- A tiny pass probes the minimap's thin light ring, to know when the minimap is on screen. While it's gone (the buy menu, the scoreboard), the game shows untouched.
- **Finding the minimap:** every 15 frames a tiny pass is read back to the CPU, a few frames late so it never stalls. Only when the filter isn't sure where the minimap is does it try other ring sizes and positions. A ring found twice in a row is taken and saved.
- **Which map:** Valorant's log names it as a match loads. If it doesn't, or the map is new, a CPU search compares a tiny copy of the minimap with every map's picture.
- **Where the map is:** each frame, the clean picture is matched to the minimap: a search over 96 turns, then two Gauss-Newton steps that solve for the turn, scale and position together. The result is filtered over time so it neither lags nor shakes, and the clean map is drawn only while the tracker is sure.
- **Icons:** wherever the minimap is much more colorful or darker than the clean picture, something sits on the map. Your own icon is found by its pale-yellow outline, from rays cast in 8 directions, and confirmed on 8 spokes.
- Passes run in levels, each reading only what earlier levels made, because the costliest thing on a GPU is a pass waiting for the one before it. `data/minimap-cover.effect` describes each pass.

## Network and privacy

No account and no telemetry. The plugin makes two kinds of request, each carrying only its version (in the User-Agent):

- **Updates.** Soon after OBS starts, then every few hours, it asks `https://sindruid.com/streamtools/api/mapcover/update` for the newest version. The service doesn't count it. An update downloads only when you click Update, and its SHA-256 is checked before the installer runs.
- **Maps.** For the clean map, it downloads Valorant's map list and minimap pictures from [valorant-api.com](https://valorant-api.com), a community API that isn't Riot's, into OBS's `plugin_config/mapcover/maps/`. It fetches the list again once a week, or when Valorant loads a map it doesn't know.

It reads only the map's name from Valorant's log (`%LOCALAPPDATA%\VALORANT\Saved\Logs\ShooterGame.log`), and nothing from the log leaves your PC.

The settings page is served by the plugin on `127.0.0.1` only and loads nothing from the internet. Every API call needs a random key, saved encrypted for your Windows user, and requests from other websites are refused. The website and the update service are separate from the plugin and not part of this source.

## Layout

| Path | What |
|---|---|
| `src/` | The plugin. `plugin-main` registers everything. `cover.cpp` is the filter: its passes, finding the minimap, tracking the map, your image and the preview. `maps.cpp` downloads the maps' pictures and reads which map is loading. `acquire.cpp` is the CPU search for the map and its place. `picture.cpp` decodes your image (WIC). `server.cpp` is the loopback server for the page, and `settings.cpp` its API. `updater.cpp` is the Update card. `net.cpp` does HTTP over OBS's libcurl. |
| `data/` | Installed to `mapcover/data/`: the shader (`minimap-cover.effect`), `locale/`, the settings page (`settings/`) and the Update card (`update/`). |
| `tools/package.py` | Builds the release dll (`--build`), then the installer and the zip in `dist/`. |
| `tools/settings-dev.mjs` | Serves the settings page with a fake OBS (see the file for the states it fakes). |
| `tools/installer/`, `tools/zip/` | The Inno Setup installer (`mapcover.iss`) and the text files in the zip. |

Pictures added on the settings page are saved in OBS's `plugin_config/mapcover/images/`. When OBS starts, the plugin deletes the ones no scene collection uses any more.

## Build

You need Visual Studio 2022 with C++, and CMake 3.28+. The first configure downloads OBS's sources and dependencies into `.deps/`.

```
cmake --preset windows-x64
cmake --build --preset windows-x64
```

The build is [obs-plugintemplate](https://github.com/obsproject/obs-plugintemplate) with only its Windows parts. It installs `mapcover.dll` straight into `mapcover/`, the layout OBS 33 loads. `tools/package.py` also puts a copy in `mapcover/bin/64bit/`, the only place OBS 32 looks.

`-DMAPCOVER_TEST_ID=ON` builds it under its own filter id (`sindruid_minimap_cover_test`), hotkey and menu names, so a development build never touches your real filters. `package.py` refuses to ship that build.

## Working on the settings page

- `node tools/settings-dev.mjs 8790`, then open `http://127.0.0.1:8790/settings/?k=found`: the page with a fake OBS.
- `MAPCOVER_PAGES` set to this `data/` folder makes a real OBS serve the page from there (edit, then reload) and start the server at once.
- `MAPCOVER_BACKEND` points the Update card at another server.
- `MAPCOVER_SETUP_DIR` makes a test install (`/DTest=1 /DTestDir=...` in `mapcover.iss`) count as installed by Setup, for testing the Update card and Uninstall in a portable OBS.

## Uninstalling from inside OBS

**Uninstall…** in the settings page's footer (also on the page shown before there's a filter) can also take Map Cover's filters off every source in every scene collection (each file keeps a `.bak`) and delete its config folder. It runs Windows' own uninstaller (`/MAPCOVERUNINSTALL=<uninstall.txt>`, see the top of `mapcover.iss`), closes OBS, and opens it again once `mapcover.dll` is gone. It refuses while OBS is live, recording and so on. A copy installed by hand is told which folder to delete. Files go to `%TEMP%\mapcover-uninstall\`.

## Releasing

1. Bump `version` in `buildspec.json`.
2. Run `python tools/package.py --build`. The plugin is GPL, so `SOURCE.txt` in the zip names this repository (`SOURCE_URL` in `package.py`).
3. Publish the installer on the website. The Update card then offers it to every installed copy.

## License

GPL-2.0-or-later (`LICENSE`), like OBS Studio.

Valorant Map Cover isn't made, endorsed or supported by Riot Games. Valorant is a trademark of Riot Games, Inc.
