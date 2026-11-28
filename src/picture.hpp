// Your image for the minimap, decoded with Windows' own WIC (not OBS's image loader, whose exports
// differ between OBS versions): PNG, JPEG, GIF (animated too), BMP, TIFF, and WebP where Windows
// has its codec. Any thread but the graphics one; it can take a while for a big GIF.
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace mapcover {

struct Picture {
	int w = 0, h = 0;                         // after shrinking (see decode_picture)
	std::vector<std::vector<uint8_t>> frames; // w*h premultiplied BGRA each; an animation's composed
	std::vector<double> delays;               // seconds each frame shows
	std::string error;                        // why there are no frames
	bool too_big = false;                     // ... because the picture is too big to use
	bool ok() const { return !frames.empty() && error.empty(); }
};

// Big pictures are shrunk (Fant filter) to at most max_side px, and an animation further so all its
// frames fit in max_bytes. A GIF stops between frames once *stop is set. Never throws.
Picture decode_picture(const std::string &path, const std::atomic<bool> *stop = nullptr, int max_side = 1024,
		       size_t max_bytes = 192u << 20);

} // namespace mapcover
