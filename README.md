# Valorant Map Cover

> **Looking for Valorant Map Cover itself?** Get the installer and see it in action at **[sindruid.com/streamtools/valorant-map-cover](https://sindruid.com/streamtools/valorant-map-cover)**.
>
> This repository is only the plugin's source code. It has no downloads.

Valorant Map Cover is an OBS Studio plugin (Windows only) that hides Valorant's minimap on stream. It can show a clean map (no teammates, no vision cones; you stay) or cover the whole minimap, so viewers can't use your stream to see where your team is. It finds the minimap by itself and follows it when you change its size in Valorant's settings.

It adds:

- **Valorant Map Cover** (`sindruid_minimap_cover`): a video filter for the source that shows Valorant. It works on any source that shows the whole game screen at 16:9: a Game Capture, a Window Capture (with Client Area on), a Display Capture of the screen Valorant runs full screen on, a capture card or a recording. The settings page lists these first, with a tip for each.
- **Tools → Valorant Map Cover: Settings**: a page in your browser with every setting, presets, a live before/after preview and the Update card. The filter's own properties have a button that opens it too.
- A hotkey, **Valorant Map Cover: on / off**, that turns every cover on or off.

Needs OBS Studio 32 or newer on Windows 10 or 11.

## The layers

Each layer has its own strength, from *Off* to 100% in steps of 10%, and they mix freely.

1. **Clean map.** The minimap is redrawn from a clean picture of the map, turned, scaled and placed exactly where Valorant draws it: no teammates, no vision cones, no pings. Your own icon shows through (**Show yourself**, on by default): it is found wherever it is by its pale-yellow outline, and only the inside of that outline and its tip come from the game. The game's own bombsite letters stay, except while an icon is right next to one. Where an icon reaches past the map's edge, the game around it is filled in. Just after a new map loads, before the map is placed, the minimap is filled with the game around it instead.
2. **Blend into the game.** The minimap is filled with the colors just outside it. Below 100%, the clean map shows through, blurred.
3. **Your image.** A picture or animated GIF placed exactly over the minimap: cut to its circle, or the whole picture fitted inside, at 50–150% size.

The first keeps the map readable for viewers. The other two cover it.

## How it works

Everything runs on the GPU, and nothing waits on it.

- Each frame, only the area around the minimap (about 530 × 530 px at 1080p) is copied. The frame itself is drawn straight to the output.
- A tiny pass probes the minimap's thin light ring. That's how the filter knows the minimap is on screen, holds through flashes, and fades in and out. While the ring is gone (the buy menu, the scoreboard), the game shows untouched.
- **Which map:** Valorant's own log names the map as a match loads. If it doesn't, or the map is new, a search on the CPU compares a tiny copy of the minimap with every map's picture.
- **Where the map is:** each frame, the clean picture is matched to the minimap. First comes a search over 96 turns: all the way round, or near the predicted turn while the map is locked. Then two Gauss-Newton steps, on a blurred and then a sharp copy of the picture, solve for the turn, the scale and the position together. The result is filtered over time, so the map neither lags nor shakes. The clean map is only drawn while the tracker is sure it's right.
- **Icons:** wherever the minimap is much more colorful or darker than the clean picture, something sits on the map. This test skips the last pixel or so inside the map's edge, where the game behind bleeds in; at the minimap's center (where your icon usually is), colour off the map counts too. Off the map's edge, those spots are filled with the game around them.
- **Your own icon:** its own pass, alongside the tracking. Each 8 px cell where the outline's pale yellow is around casts 8 rays for a thin band of that colour 5-14 px out. Opposite rays give the ring's center; in a stack, where a teammate hides one side, the hits are fitted to a circle of the ring's known size instead. A shape check then confirms it on 8 spokes: a portrait inside (not pale, not flat like the floor), the ring at 8-9.5 px, little pale colour beyond. Finding the icon takes 5 of the 8 ring spokes; keeping it, from last frame's center, takes 3. If the outline's colour drops out for a frame, last frame's center is kept for up to 3 frames while that colour is still round it. The clean map shows the game inside the ring, and the tip where it is yellower than the map under it (a vision cone over a bombsite only lifts the site's colour).
- Every 15 frames a tiny pass is read back to the CPU a few frames late, so it never stalls. Only when the filter isn't sure where the minimap is does it score other ring sizes and positions. A ring found twice in a row is taken and saved.
- The layers are drawn only inside the cover's box.

With the clean map on, all of this costs about 0.15 ms of GPU time per frame at 1080p, and about 0.18 ms with **Show yourself** (measured on an RX 7600). The passes run in "levels", where each level's passes only read what earlier levels made. That's because the most expensive thing on the GPU is a pass waiting for the one before it.

`data/minimap-cover.effect` describes each pass.

## Network and privacy

There is no account and no telemetry. The plugin makes two kinds of request on its own. Both carry nothing but the plugin's version (in their User-Agent).

- **The Update card.** Soon after OBS starts, then every few hours, it asks `https://sindruid.com/streamtools/api/mapcover/update` for the newest version. The service doesn't count it. An update is downloaded only when you click Update on the settings page, and its SHA-256 is checked against that answer before the installer runs.
- **The maps.** For the clean map, the plugin downloads Valorant's list of maps and each map's minimap picture from [valorant-api.com](https://valorant-api.com), a community API that isn't Riot's. It saves them in OBS's `plugin_config/mapcover/maps/`. It fetches the list again once a week, or when Valorant loads a map it doesn't know yet.

To know which map is loading, the plugin reads Valorant's log (`%LOCALAPPDATA%\VALORANT\Saved\Logs\ShooterGame.log`) on your PC. It only looks at the map's name, and nothing from the log leaves your PC.

The settings page is served by the plugin itself, on `127.0.0.1` only, and loads nothing from the internet. Its address carries a random key, saved encrypted for your Windows user. Every API call needs that key, and requests from other websites are refused. The website and the update service are separate from the plugin and not part of this source.

## Layout

| Path | What |
|---|---|
| `src/` | The plugin. `plugin-main` registers everything. `cover.cpp` is the filter: its passes, finding the minimap, tracking the map, your image, and the preview picture. `maps.cpp` downloads the maps' pictures and reads which map is loading from Valorant's log. `acquire.cpp` is the CPU search that finds the map and its place when the tracker can't. `picture.cpp` decodes your image with Windows' WIC. `server.cpp` is the loopback HTTP server the page talks to. `settings.cpp` is the page's API. `updater.cpp` is the Update card. `net.cpp` does HTTP over OBS's libcurl. |
| `data/` | Installed to `mapcover/data/`: the shader (`minimap-cover.effect`), `locale/`, the settings page (`settings/`) and the Update card (`update/`). |
| `tools/package.py` | Builds the release dll (`--build`), then the installer and the zip in `dist/`. |
| `tools/settings-dev.mjs` | Serves the settings page with a fake OBS, to work on it without OBS (see the file for the states it can fake). |
| `tools/installer/` | The Inno Setup installer (`mapcover.iss`) and its art (`make-art.py`). |
| `tools/zip/` | The text files that ship in the zip. |

Pictures added on the settings page are saved in OBS's `plugin_config/mapcover/images/`. When OBS starts, the plugin deletes the ones that no scene collection uses any more.

## Build

You need Visual Studio 2022 with C++ and CMake 3.28 or newer. The first configure downloads OBS's sources and dependencies into `.deps/`.

```
cmake --preset windows-x64
cmake --build --preset windows-x64
```

The build is based on [obs-plugintemplate](https://github.com/obsproject/obs-plugintemplate), with only its Windows parts kept. `cmake/windows/helpers.cmake` installs `mapcover.dll` straight into `mapcover/`, the layout OBS 33 loads. `tools/package.py` also puts a copy in `mapcover/bin/64bit/`, the only place OBS 32 looks; OBS 33 skips that copy (it calls the layout legacy).

`-DMAPCOVER_TEST_ID=ON` builds it under its own filter id (`sindruid_minimap_cover_test`), hotkey and menu names ("(plugin test)"), so a development build never touches your real filters' settings. `package.py` refuses to ship that build.

## Working on the settings page

- `node tools/settings-dev.mjs 8790`, then open `http://127.0.0.1:8790/settings/?k=found`, serves the page with a fake OBS.
- In a real OBS, set the environment variable `MAPCOVER_PAGES` to this `data/` folder before starting it. OBS then serves the page from there (edit, then reload) and starts the server at once.
- `MAPCOVER_BACKEND` points the Update card at another server, for testing it.
- `MAPCOVER_SETUP_DIR` makes a test install (`/DTest=1 /DTestDir=...` in `mapcover.iss`) count as installed by Setup, for testing the Update card and Uninstall in a portable OBS.

## Uninstalling from inside OBS

The settings page's footer has **Uninstall…**, and so does the page shown before there's a filter (`data/update/uninstall.js`, also in `src/updater.cpp`). The dialog offers to take Map Cover's filters off every source in every scene collection, and to delete its config folder (your pictures, the minimap pictures).

The plugin starts the uninstaller Windows' "Installed apps" uses, in uninstall mode (`/MAPCOVERUNINSTALL=<uninstall.txt>`, see the top of `mapcover.iss`). Once Windows gives permission, the plugin takes the filters off if asked: live in the open collection, and in the other collections' files, each keeping a `.bak`. It then starts a small hidden script that reopens OBS once `mapcover.dll` is gone, and closes OBS. (The uninstaller runs elevated, so it can't open OBS as the user.) The uninstaller waits for OBS to be gone and removes Map Cover.

It refuses while OBS is live, recording and so on. A copy installed by hand gets told which folder to delete. Its files are in `%TEMP%\mapcover-uninstall\`.

## Releasing

1. Bump `version` in `buildspec.json`.
2. Run `python tools/package.py --build`. The plugin is GPL, so `SOURCE.txt` in the zip names this repository (`SOURCE_URL` in `package.py`).
3. Publish the installer on the website. The Update card then offers it to every installed copy.

## License

GPL-2.0-or-later (see `LICENSE`), like OBS Studio.

Valorant Map Cover isn't made, endorsed or supported by Riot Games. Valorant is a trademark of Riot Games, Inc.
