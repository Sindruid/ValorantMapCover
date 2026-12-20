/*
Valorant Map Cover: hides Valorant's minimap (teammates, vision cones, or all of it) on stream.
Copyright (C) 2026 Sindruid

This program is free software; you can redistribute it and/or modify it under the terms of the GNU
General Public License as published by the Free Software Foundation; either version 2 of the
License, or (at your option) any later version.

This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without
even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
General Public License for more details.

You should have received a copy of the GNU General Public License along with this program. If
not, see <https://www.gnu.org/licenses/>
*/

#include "cover.hpp"
#include "maps.hpp"
#include "net.hpp"
#include "server.hpp"
#include "settings.hpp"
#include "updater.hpp"
#include "util.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>
#include <plugin-support.h>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE(PLUGIN_NAME, "en-US")

using namespace mapcover;

MODULE_EXPORT const char *obs_module_description(void)
{
	return "Valorant Map Cover: hides Valorant's minimap on stream (a clean map without teammates or vision cones, or all of it).";
}

#ifdef MAPCOVER_TEST_ID
static const char *HOTKEY = "mapcover_test.toggle";
static const char *HOTKEY_LABEL = "Valorant Map Cover (plugin test): on / off";
static const char *MENU = "Valorant Map Cover (plugin test): Settings";
#else
static const char *HOTKEY = "mapcover.toggle";
static const char *HOTKEY_LABEL = "Valorant Map Cover: on / off";
static const char *MENU = "Valorant Map Cover: Settings";
#endif

static obs_hotkey_id hotkey_id = OBS_INVALID_HOTKEY_ID;

// A frontend hotkey's binding is kept by whoever registered it: here, in the scene collection.
static void on_save(obs_data_t *save, bool saving, void *)
{
	if (hotkey_id == OBS_INVALID_HOTKEY_ID)
		return;
	if (saving) {
		obs_data_array_t *a = obs_hotkey_save(hotkey_id);
		obs_data_set_array(save, HOTKEY, a);
		obs_data_array_release(a);
	} else {
		obs_data_array_t *a = obs_data_get_array(save, HOTKEY);
		obs_hotkey_load(hotkey_id, a);
		obs_data_array_release(a);
	}
}

static bool loaded = false; // OBS_FRONTEND_EVENT_FINISHED_LOADING came

static void on_event(enum obs_frontend_event ev, void *)
{
	switch (ev) {
	case OBS_FRONTEND_EVENT_FINISHED_LOADING:
		updater_loaded();
		tidy_images();
		loaded = true;
		server::set_phase(server::Phase::Up);
		break;
	// The settings API waits while another scene collection loads (it lists that collection's
	// covers). OBS's own first load counts as starting, not as a switch.
	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGING:
		if (loaded)
			server::set_phase(server::Phase::Switching);
		break;
	case OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED:
		if (loaded)
			server::set_phase(server::Phase::Up);
		break;
	// the Update card waits while any of these runs: updating closes OBS
	case OBS_FRONTEND_EVENT_STREAMING_STARTING:
	case OBS_FRONTEND_EVENT_STREAMING_STARTED:
	case OBS_FRONTEND_EVENT_STREAMING_STOPPED:
	case OBS_FRONTEND_EVENT_RECORDING_STARTING:
	case OBS_FRONTEND_EVENT_RECORDING_STARTED:
	case OBS_FRONTEND_EVENT_RECORDING_STOPPED:
	case OBS_FRONTEND_EVENT_REPLAY_BUFFER_STARTING:
	case OBS_FRONTEND_EVENT_REPLAY_BUFFER_STARTED:
	case OBS_FRONTEND_EVENT_REPLAY_BUFFER_STOPPED:
	case OBS_FRONTEND_EVENT_VIRTUALCAM_STARTED:
	case OBS_FRONTEND_EVENT_VIRTUALCAM_STOPPED:
		updater_output_changed(ev == OBS_FRONTEND_EVENT_STREAMING_STARTING ||
				       ev == OBS_FRONTEND_EVENT_RECORDING_STARTING ||
				       ev == OBS_FRONTEND_EVENT_REPLAY_BUFFER_STARTING);
		break;
	case OBS_FRONTEND_EVENT_EXIT:
		server::set_phase(server::Phase::Closing);
		updater_stop();
		net_abort();
		break;
	default:
		break;
	}
}

bool obs_module_load(void)
{
	net_init();
	maps::start();
	register_cover();
	set_open_settings([] { open_settings(); });
	hotkey_id = obs_hotkey_register_frontend(
		HOTKEY, HOTKEY_LABEL,
		[](void *, obs_hotkey_id, obs_hotkey_t *, bool pressed) {
			if (pressed)
				toggle_covers();
		},
		nullptr);
	set_toggle_hotkey(hotkey_id);
	obs_frontend_add_save_callback(on_save, nullptr);
	updater_start();
	obs_frontend_add_event_callback(on_event, nullptr);
	obs_frontend_add_tools_menu_item(MENU, [](void *) { open_settings(); }, nullptr);
	// Once the settings page has been used on this PC (or while developing it), the server runs
	// from the start, so a page left open reconnects after OBS restarts or updates.
	server::start_if_used();
	info("loaded (version %s), filter id %s", PLUGIN_VERSION, filter_id());
	return true;
}

void obs_module_unload(void)
{
	obs_frontend_remove_event_callback(on_event, nullptr);
	obs_frontend_remove_save_callback(on_save, nullptr);
	updater_stop();
	server::stop();
	stop_covers();
	maps::stop();
	set_toggle_hotkey(OBS_INVALID_HOTKEY_ID);
	if (hotkey_id != OBS_INVALID_HOTKEY_ID)
		obs_hotkey_unregister(hotkey_id);
	net_shutdown();
	info("unloaded");
}
