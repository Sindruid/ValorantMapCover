# Valorant Map Cover

> **Looking for Valorant Map Cover itself?** Get the installer and see it in action at **[sindruid.com/streamtools/valorant-map-cover](https://sindruid.com/streamtools/valorant-map-cover)**.
>
> This repository is only the plugin's source code. It has no downloads.

Valorant Map Cover is an OBS Studio plugin (Windows only) that hides Valorant's minimap on stream. It can hide your teammates, their vision cones, or the whole minimap, so viewers can't use your stream to see where your team is. It finds the minimap by itself and follows it when you change its size in Valorant's settings.

It adds:

- **Valorant Map Cover** (`sindruid_minimap_cover`): a video filter for the source that shows Valorant. It works on any source that shows the whole game screen at 16:9: a Game Capture, a Window Capture (with Client Area on), a Display Capture of the screen Valorant runs full screen on, a capture card or a recording. The settings page lists these first, with a tip for each.
- **Tools → Valorant Map Cover: Settings**: a page in your browser with every setting, presets, a live before/after preview and the Update card. The filter's own properties have a button that opens it too.
- A hotkey, **Valorant Map Cover: on / off**, that turns every cover on or off.

Needs OBS Studio 33 or newer on Windows 10 or 11.

## The layers

Each layer has its own strength, from *Off* to 100% in steps of 10%, and they mix freely.

1. **Hide vision cones.** Teammates' light gray wedges go back to the floor's gray (on a bombsite, back to the site's yellow). Your own cone can stay.
2. **Hide teammates.** Each teammate icon (ring, arrow, portrait) is found as a whole and painted over with the map around it, so walls and site edges carry on straight through it.
3. **Blend into the game.** The minimap is filled with the colors just outside it. Below 100%, the map (with cones and teammates already removed) shows through, blurred.
4. **Your image.** A picture or animated GIF placed exactly over the minimap: cut to its circle, or the whole picture fitted inside, at 50–150% size.

The first two keep the map readable for viewers. The last two cover it.

## How it works

Everything runs on the GPU, and nothing waits on it.

- Each frame, only the area around the minimap (about 530 × 530 px at 1080p) is copied. The frame itself is drawn straight to the output.
- One pixel probes the minimap's thin light ring. That's how the filter knows the minimap is on screen, holds through flashes and menus, and fades in and out.
- Every 15 frames a tiny pass is read back to the CPU a few frames late, so it never stalls. Only when the filter isn't sure where the minimap is does it score other ring sizes and positions. A ring found twice in a row is taken and saved.
- The layers are drawn only inside the cover's box.

`data/minimap-cover.effect` describes each pass.

## Network and privacy

There is no account and no telemetry. The plugin makes one kind of request on its own: soon after OBS starts, then every few hours, the Update card asks `https://sindruid.com/streamtools/api/mapcover/update` for the newest version. That request carries nothing but the plugin's version (in its User-Agent), and the service doesn't count it. An update is downloaded only when you click Update on the settings page, and its SHA-256 is checked against that answer before the installer runs.

The settings page is served by the plugin itself, on `127.0.0.1` only, and loads nothing from the internet. Its address carries a random key, saved encrypted for your Windows user. Every API call needs that key, and requests from other websites are refused. The website and the update service are separate from the plugin and not part of this source.

## Layout

| Path | What |
|---|---|
| `src/` | The plugin. `plugin-main` registers everything. `cover.cpp` is the filter: its passes, finding the minimap, your image, and the preview picture. `picture.cpp` decodes your image with Windows' WIC. `server.cpp` is the loopback HTTP server the page talks to. `settings.cpp` is the page's API. `updater.cpp` is the Update card. `net.cpp` does HTTP over OBS's libcurl. |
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

The build is based on [obs-plugintemplate](https://github.com/obsproject/obs-plugintemplate), with only its Windows parts kept. `cmake/windows/helpers.cmake` installs `mapcover.dll` straight into `mapcover/` instead of `mapcover/bin/64bit/`, which OBS 33 marks as legacy.

`-DMAPCOVER_TEST_ID=ON` builds it under its own filter id (`sindruid_minimap_cover_test`), hotkey and menu names ("(plugin test)"), so a development build never touches your real filters' settings. `package.py` refuses to ship that build.

## Working on the settings page

- `node tools/settings-dev.mjs 8790`, then open `http://127.0.0.1:8790/settings/?k=found`, serves the page with a fake OBS.
- In a real OBS, set the environment variable `MAPCOVER_PAGES` to this `data/` folder before starting it. OBS then serves the page from there (edit, then reload) and starts the server at once.
- `MAPCOVER_BACKEND` points the Update card at another server, for testing it.

## Releasing

1. Bump `version` in `buildspec.json`.
2. Run `python tools/package.py --build`. The plugin is GPL, so `SOURCE.txt` in the zip names this repository (`SOURCE_URL` in `package.py`).
3. Publish the installer on the website. The Update card then offers it to every installed copy.

## License

GPL-2.0-or-later (see `LICENSE`), like OBS Studio.

Valorant Map Cover isn't made, endorsed or supported by Riot Games. Valorant is a trademark of Riot Games, Inc.
