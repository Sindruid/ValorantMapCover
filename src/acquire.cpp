// The CPU search (see acquire.hpp). Score of a pose: over ~300 spots of the ring, the weighted
// agreement of "looks like map" (+1/-1) with the picture's blurred alpha (+1/-1); the same score
// the GPU's turn search uses. First the turn and scale with the map's center at the ring's center
// (Valorant's default: the minimap doesn't follow you); if that doesn't fit, also where the map is
// (a grid over the picture). The best few are then refined.
#include "acquire.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>

namespace mapcover::acquire {

namespace {

constexpr double PI = 3.14159265358979;
constexpr double ACCEPT = 0.42;
constexpr double SCALES[] = {0.8, 0.87, 0.94, 1.0, 1.07, 1.15, 1.25};

struct Pt {
	float dx, dy, t, w;
};

struct Pose {
	double th, lns, ux, uy, s;
};

double sample(const std::vector<float> &a, double u, double v)
{
	const int n = maps::ACQ_N;
	double x = u / 4.0 - 0.5, y = v / 4.0 - 0.5; // texel centers
	if (x < -1 || y < -1 || x > n || y > n)
		return 0;
	int x0 = (int)std::floor(x), y0 = (int)std::floor(y);
	double fx = x - x0, fy = y - y0;
	auto at = [&](int i, int j) -> double {
		return (i < 0 || j < 0 || i >= n || j >= n) ? 0.0 : a[(size_t)j * n + i];
	};
	return (at(x0, y0) * (1 - fx) + at(x0 + 1, y0) * fx) * (1 - fy) + (at(x0, y0 + 1) * (1 - fx) + at(x0 + 1, y0 + 1) * fx) * fy;
}

struct Scorer {
	const std::vector<Pt> &pts;
	double wsum;
	const std::vector<float> &a;

	double operator()(const Pose &p) const
	{
		double c = std::cos(p.th), s = std::sin(p.th), inv = std::exp(-p.lns);
		double acc = 0;
		for (const Pt &q : pts) {
			double u = p.ux + (c * q.dx + s * q.dy) * inv;
			double v = p.uy + (-s * q.dx + c * q.dy) * inv;
			acc += q.w * q.t * (2 * sample(a, u, v) - 1);
		}
		return acc / wsum;
	}
};

// Coordinate descent around p, the steps halving; the scale kept within lo..hi (ln). Valorant's
// minimap zoom only spans about 1.33x, and without the limit a faint minimap (a flash, a fade) can
// lead the scale off to a false fit at half the size.
Pose refine(const Scorer &f, Pose p, double dth, double dls, double du, int rounds, double lo, double hi)
{
	p.s = f(p);
	for (int r = 0; r < rounds; r++) {
		bool moved = true;
		for (int guard = 0; moved && guard < 8; guard++) {
			moved = false;
			for (int k = 0; k < 4; k++) {
				double step = k == 0 ? dth : k == 1 ? dls : du;
				if (step <= 0)
					continue;
				for (int sgn = -1; sgn <= 1; sgn += 2) {
					Pose q = p;
					double *v = k == 0 ? &q.th : k == 1 ? &q.lns : k == 2 ? &q.ux : &q.uy;
					*v += sgn * step;
					if (k == 1 && (q.lns < lo || q.lns > hi))
						continue;
					q.s = f(q);
					if (q.s > p.s + 1e-6) {
						p = q;
						moved = true;
					}
				}
			}
		}
		dth *= 0.5, dls *= 0.5, du *= 0.5;
	}
	return p;
}

void keep_best(std::vector<Pose> &best, const Pose &p, size_t n)
{
	if (best.size() < n || p.s > best.back().s) {
		best.push_back(p);
		std::sort(best.begin(), best.end(), [](const Pose &a, const Pose &b) { return a.s > b.s; });
		if (best.size() > n)
			best.pop_back();
	}
}

Pose search_map(const std::vector<Pt> &pts, double wsum, const std::vector<float> &acq, double ls0,
		const std::atomic<bool> *stop)
{
	Scorer f{pts, wsum, acq};
	const double c = maps::REF_N / 2.0;
	const double lo = ls0 + std::log(0.7), hi = ls0 + std::log(1.4);
	// the map's center at the ring's center
	std::vector<Pose> best;
	for (double sc : SCALES)
		for (int i = 0; i < 180; i++) {
			Pose p{i * PI / 90, ls0 + std::log(sc), c, c, 0};
			p.s = f(p);
			keep_best(best, p, 4);
		}
	Pose top{0, 0, 0, 0, -2};
	for (auto &b : best) {
		Pose r = refine(f, b, PI / 90, 0.03, 4, 3, lo, hi);
		if (r.s > top.s)
			top = r;
	}
	if (top.s >= ACCEPT + 0.08)
		return top;
	// anywhere on the map: first with a quarter of the spots
	std::vector<Pt> few;
	double wfew = 0;
	for (size_t i = 0; i < pts.size(); i += 4)
		few.push_back(pts[i]), wfew += pts[i].w;
	Scorer g{few, wfew, acq};
	best.clear();
	for (double sc : {0.87, 1.0, 1.15})
		for (int i = 0; i < 60; i++) {
			if (stop && *stop)
				return top;
			for (double uy = 96; uy <= 928; uy += 32)
				for (double ux = 96; ux <= 928; ux += 32) {
					Pose p{i * PI / 30, ls0 + std::log(sc), ux, uy, 0};
					p.s = g(p);
					keep_best(best, p, 8);
				}
		}
	for (auto &b : best) {
		Pose r = refine(f, b, PI / 30, 0.07, 16, 5, lo, hi);
		if (r.s > top.s)
			top = r;
	}
	return top;
}

} // namespace

Result search(const Request &req, const std::atomic<bool> *stop)
{
	Result res;
	const int N = FEAT_N;
	if ((int)req.m.size() != N * N || (int)req.w.size() != N * N || req.radius <= 0 || req.scale <= 0)
		return res;
	// the spots (every other one: ~800 inside the ring)
	std::vector<Pt> pts;
	double wsum = 0;
	for (int y = 0; y < N; y += 2)
		for (int x = (y / 2) & 1; x < N; x += 2) {
			double qx = (x + 0.5) / N * 2 - 1, qy = (y + 0.5) / N * 2 - 1;
			float w = req.w[(size_t)y * N + x];
			if (qx * qx + qy * qy > 0.85 || w < 0.2)
				continue;
			pts.push_back({(float)(qx * req.radius), (float)(qy * req.radius), 2 * req.m[(size_t)y * N + x] - 1, w});
			wsum += w;
		}
	if (pts.size() < 100)
		return res;
	double ls0 = std::log(req.scale * req.radius);
	for (auto &m : req.maps) {
		if (stop && *stop)
			break;
		if (!m || (int)m->acq.size() != maps::ACQ_N * maps::ACQ_N)
			continue;
		Pose p = search_map(pts, wsum, m->acq, ls0, stop);
		// pinned at the scale's limit (refine): not a fit, the minimap is too faint to tell
		if (p.lns < ls0 + std::log(0.72) || p.lns > ls0 + std::log(1.36))
			continue;
		if (p.s > res.score) {
			res.second = res.score;
			res.score = p.s;
			res.uuid = m->uuid;
			res.theta = std::remainder(p.th, 2 * PI);
			res.lns = p.lns;
			res.ux = p.ux, res.uy = p.uy;
		} else {
			res.second = std::max(res.second, p.s);
		}
	}
	res.ok = res.score >= ACCEPT && (req.maps.size() < 2 || res.score - res.second >= 0.05);
	return res;
}

} // namespace mapcover::acquire
