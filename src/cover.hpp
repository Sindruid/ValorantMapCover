// The Valorant Map Cover filter (cover.cpp): put it on the game capture and it works on Valorant's
// minimap, only while the minimap is on screen. The GPU side is data/minimap-cover.effect (the repo's
// filters/minimap-cover.effect, installed beside the dll).
#pragma once

#include <obs-module.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace mapcover {

// The filter's id (a MAPCOVER_TEST_ID build has its own, see CMakeLists.txt).
const char *filter_id();

void register_cover();
// Before unloading: waits (a few seconds at most) for images still being decoded.
void stop_covers();

// What the "Open the settings page" button in the filter's properties does (set once at load).
void set_open_settings(std::function<void()> fn);

// What the settings page shows for one filter (any thread).
struct CoverStatus {
	std::string name;                  // the filter's name
	std::string parent;                // the source it's on
	bool enabled = false;              // the filter's eye
	bool showing = false;              // its source is shown somewhere (program, preview or a projector)
	bool active = false;               // its source is in the program (on stream)
	double age_s = 1e9;                // since the filter last drew (a hidden or disabled filter doesn't)
	int seen = -1;                     // the minimap: 1 on screen, 0 not, -1 not known yet
	double absent_s = 0.0;             // how long it hasn't been seen
	double fit = -1.0;                 // how well the ring fits (0..1), -1 not known
	bool searching = false;            // looking for the minimap at other sizes
	double cx = 0, cy = 0, radius = 0; // the ring (px at 1080p)
	int width = 0, height = 0;         // the source's size
	bool img_ok = true;                // your image loaded (or none is chosen)
	bool img_too_big = false;          // ... it didn't, because it's too big
	int img_w = 0, img_h = 0;          // its size
	std::string img_file;              // the file it last tried to load
	std::string map;                   // the clean map drawn ("" none yet)
	bool map_by_log = false;           // ... named by Valorant's log (else found by looking)
	int track = -1;                    // the clean map: -1 off, 0 looking for where the map is, 1 placed
	double match = -1;                 // how well the map matches (0..1), -1 not known
};

// Every Map Cover filter in the scene collection, with a reference each (release with
// obs_source_release). UI or any thread.
std::vector<obs_source_t *> all_covers();
CoverStatus cover_status(obs_source_t *filter);

// Turn the covers off if any is on, otherwise on (the hotkey and the page's switch).
bool toggle_covers();

// A small picture of the minimap for the settings page's preview: SNAP x SNAP pixels "before" (the
// game) then SNAP x SNAP "after" (what goes out), side by side, RGBA. Asks the filter for one and
// waits up to `wait_ms` for its next frame (any thread but the graphics one). False if it didn't
// draw meanwhile (disabled, or its source isn't shown anywhere).
constexpr int SNAP = 320;
bool cover_snapshot(obs_source_t *filter, std::vector<uint8_t> &rgba, int wait_ms = 300);

} // namespace mapcover
