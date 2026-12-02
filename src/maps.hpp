// Valorant's maps, for the clean layer: a clean picture of each map's minimap, and which map
// Valorant is on right now.
//
// The pictures come from valorant-api.com (a free, open catalog of Valorant's game files): the list
// of maps once a week, and each map's minimap picture once. They are kept in the plugin's config
// folder (maps/). Which map is on comes from Valorant's own log on this PC
// (%LOCALAPPDATA%\VALORANT\Saved\Logs\ShooterGame.log): only the map's name is read from it, and
// nothing from it leaves the PC. Without the log (another PC, a recording) the cover finds the map
// by looking (acquire.cpp).
//
// Everything slow (downloads, decoding, building) runs on one worker thread of its own.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace mapcover::maps {

constexpr int REF_N = 1024; // the pictures' size (reference pixels)
constexpr int ACQ_N = 256;  // the small alpha the CPU search uses (4 ref px a texel)

// One map, ready for the GPU. Half floats are IEEE 754 binary16.
struct RefMap {
	std::string uuid, key, name;          // key: Valorant's own name for it ("Juliett" is Sunset)
	std::vector<std::vector<uint8_t>> col; // REF_N^2 premultiplied BGRA, then each mip level down to 1x1
	std::vector<uint16_t> lum;            // REF_N^2 RGBA half: luminance (blurred 1.35 px), d/du, d/dv, alpha
	std::vector<uint16_t> gn[3];          // the map's shape (alpha blurred, d/du, d/dv per ref px), RGBA half:
	int gn_n[3] = {128, 256, 512};        //   coarse (8 ref px a texel), mid (4), sharp (2)
	std::vector<float> acq;               // ACQ_N^2 alpha, blurred (CPU search)
};

// Just enough of a map to recognize it (the CPU search over every map).
struct Shape {
	std::string uuid, name;
	std::vector<float> acq; // ACQ_N^2
};

void start();
void stop(); // before unloading (waits for the worker)

// The map Valorant's log says is on ("" none or unknown: the menu, the Range, an unknown map).
// `epoch` bumps each time it changes.
std::string current(uint64_t *epoch = nullptr);

// A map ready for the GPU, or null while it's downloaded and built (asking starts that). Only the
// last two asked for are kept.
std::shared_ptr<const RefMap> get(const std::string &uuid);

// Every map's shape, for finding the map by looking. Empty until the first call has had them built
// (asking starts that).
std::vector<std::shared_ptr<const Shape>> shapes();

std::string name_of(const std::string &uuid);

struct Status {
	bool log = false;      // Valorant's log was found
	std::string map;       // what it says is on (display name), "" none
	int known = 0;         // maps in the catalog
	int ready = 0;         // ... with their picture downloaded
	std::string error;     // the catalog couldn't be fetched (and there's none saved)
};
Status status();

} // namespace mapcover::maps
