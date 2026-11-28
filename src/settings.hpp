// The settings page: a page (data/settings/) on the loopback server (server.cpp) where streamers
// set up their Map Cover filters with presets, a live before/after preview and the minimap's
// status, instead of OBS's properties dialog.
#pragma once

#include "server.hpp"

#include <obs.h>

#include <string>

namespace mapcover {

// opens the settings page in the default browser (optionally on one filter: "<source>/<filter>")
void open_settings(const std::string &which = "");

// the hotkey that turns the covers on and off (plugin-main.cpp), to show its binding
void set_toggle_hotkey(obs_hotkey_id id);

// deletes pictures the page saved that no scene collection uses any more (once OBS has loaded)
void tidy_images();

} // namespace mapcover
