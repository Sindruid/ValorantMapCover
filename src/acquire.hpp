// Finding where the map is from nothing (CPU, on a worker thread): which map, its turn, scale and
// the picture point at the ring's center. The GPU tracker (minimap-cover.effect) only searches the
// turn around what it already knows; this is for when that isn't enough: the map isn't known
// (no Valorant log), Valorant's minimap zoom changed, or the minimap keeps you centered (the map
// moves under the ring).
#pragma once

#include "maps.hpp"

#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace mapcover::acquire {

constexpr int FEAT_N = 64; // the GPU's Feat pass

struct Request {
	std::vector<float> m, w; // FEAT_N^2: how much each spot of the ring looks like map; how much it counts
	double radius = 0;       // the ring (source px)
	double scale = 0;        // the expected scale: screen px per reference px, per px of ring radius
	std::vector<std::shared_ptr<const maps::Shape>> maps; // the maps it may be
};

struct Result {
	bool ok = false;
	std::string uuid;               // the map
	double theta = 0, lns = 0;      // its turn and ln(screen px per reference px)
	double ux = 0, uy = 0;          // the reference pixel at the ring's center
	double score = -1, second = -1; // how well it fits (-1..1); the best other map's
};

// Over every map it takes about a quarter of a second of one core (tools/perf/bench). `stop` ends it
// early.
Result search(const Request &req, const std::atomic<bool> *stop);

// For measuring the search (tools/perf/bench): writes the request into `dir` as req-<n>.bin, and each
// of its maps' shapes as shape-<uuid>.bin the first time. Only when OBS starts with
// MAPCOVER_DUMP_SEARCH=<dir>.
void dump(const char *dir, const Request &req);

} // namespace mapcover::acquire
