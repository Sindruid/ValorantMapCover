// The CPU search (see acquire.hpp). Score of a pose: over ~300 spots of the ring, the weighted
// agreement of "looks like map" (+1/-1) with the picture's blurred alpha (+1/-1); the same score
// the GPU's turn search uses. First the turn and scale with the map's center at the ring's center
// (Valorant's default: the minimap doesn't follow you); if that doesn't fit, also where the map is
// (a grid over the picture). The best few are then refined.
#include "acquire.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <string>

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

// A map's alpha with zeros around it, so a sample never needs a bounds check (bilinear between texel
// centers, 0 outside: a texel outside the map counts as 0). The turn search's grid steps 8 texels at
// a time, so the rows are also kept split into 8 phases (phase k: texels k, k + 8, k + 16, ...): one
// spot's samples across the grid are then next to each other in memory.
struct Alpha {
	static constexpr int N = maps::ACQ_N;
	static constexpr int PAD = 3;               // texels of zeros on each side
	static constexpr int W = N + 2 * PAD;       // a padded row
	static constexpr int PW = (W + 7) / 8 + 1;  // a phase's row
	std::vector<float> a;                       // W x W
	std::vector<float> ph;                      // 8 phases x W rows x PW

	explicit Alpha(const std::vector<float> &src) : a((size_t)W * W, 0.0f), ph((size_t)8 * W * PW, 0.0f)
	{
		for (int y = 0; y < N; y++)
			std::copy_n(&src[(size_t)y * N], N, &a[(size_t)(y + PAD) * W + PAD]);
		for (int k = 0; k < 8; k++)
			for (int y = 0; y < W; y++)
				for (int j = 0; 8 * j + k < W; j++)
					ph[((size_t)k * W + y) * PW + j] = a[(size_t)y * W + 8 * j + k];
	}

	// (exactly the same numbers as before it was padded)
	__forceinline double sample(double u, double v) const
	{
		double x = u / 4.0 - 0.5, y = v / 4.0 - 0.5; // texel centers
		if (x < -1 || y < -1 || x > N || y > N)
			return 0;
		// floor: x + PAD > 0 here, so truncating is flooring (std::floor is a call without SSE4.1)
		int x0 = (int)(x + PAD) - PAD, y0 = (int)(y + PAD) - PAD;
		double fx = x - x0, fy = y - y0;
		const float *r0 = &a[(size_t)(y0 + PAD) * W + (x0 + PAD)], *r1 = r0 + W;
		return ((double)r0[0] * (1 - fx) + (double)r0[1] * fx) * (1 - fy) + ((double)r1[0] * (1 - fx) + (double)r1[1] * fx) * fy;
	}
	const float *phase_row(int k, int y) const { return &ph[((size_t)k * W + y) * PW]; }
};

struct Scorer {
	const std::vector<Pt> &pts;
	double wsum;
	const Alpha &a;

	double operator()(const Pose &p) const
	{
		double c = std::cos(p.th), s = std::sin(p.th), inv = std::exp(-p.lns);
		double acc = 0;
		for (const Pt &q : pts) {
			double u = p.ux + (c * q.dx + s * q.dy) * inv;
			double v = p.uy + (-s * q.dx + c * q.dy) * inv;
			acc += q.w * q.t * (2 * a.sample(u, v) - 1);
		}
		return acc / wsum;
	}
};

// The same score in floats, for ranking the first turn search's poses (the best few are refined with
// Scorer).
float score_fast(const std::vector<Pt> &pts, double wsum, const Alpha &A, const Pose &p)
{
	constexpr int N = Alpha::N, PAD = Alpha::PAD, W = Alpha::W;
	const double inv = std::exp(-p.lns);
	const float a = (float)(std::cos(p.th) * inv / 4), b = (float)(std::sin(p.th) * inv / 4);
	const float x0 = (float)(p.ux / 4 - 0.5) + PAD, y0 = (float)(p.uy / 4 - 0.5) + PAD; // (padded texels)
	float acc = 0, wt_sum = 0;
	for (const Pt &q : pts) {
		const float wt = q.w * q.t;
		wt_sum += wt;
		float x = x0 + a * q.dx + b * q.dy, y = y0 - b * q.dx + a * q.dy;
		if (x < PAD - 1 || y < PAD - 1 || x > N + PAD || y > N + PAD)
			continue;
		int xi = (int)x, yi = (int)y;
		float fx = x - xi, fy = y - yi;
		const float *r0 = &A.a[(size_t)yi * W + xi], *r1 = r0 + W;
		acc += wt * ((r0[0] * (1 - fx) + r0[1] * fx) * (1 - fy) + (r1[0] * (1 - fx) + r1[1] * fx) * fy);
	}
	return (float)((2 * (double)acc - wt_sum) / wsum);
}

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

// The grid of "where the map is" (ux, uy = 96, 128, ... 928) for one turn and scale, all at once: a
// spot's offset from the grid point doesn't change across the grid, and the grid steps whole texels
// (32 reference px = 8), so each spot's bilinear weights are worked out once and its samples are
// read along a phase row. The scores only rank the grid points (the best are refined with Scorer),
// so floats are enough.
constexpr int GRID = 27, GRID_ROW = 28; // 96..928 in steps of 32; a row of scores
void score_grid(const std::vector<Pt> &few, double wfew, const Alpha &A, double th, double lns, float *out)
{
	constexpr int N = Alpha::N, PAD = Alpha::PAD;
	const double c = std::cos(th), s = std::sin(th), inv = std::exp(-lns);
	float acc[GRID * GRID_ROW] = {};
	double wt_sum = 0;
	for (const Pt &q : few) {
		const float wt = q.w * q.t;
		wt_sum += wt;
		// the sample at grid point (0, 0); grid point (gx, gy) is 8 gx, 8 gy texels further
		double x = (96 + (c * q.dx + s * q.dy) * inv) / 4.0 - 0.5;
		double y = (96 + (-s * q.dx + c * q.dy) * inv) / 4.0 - 0.5;
		// grid points whose sample is on the map or within a texel of it (else it counts 0)
		int gx0 = std::max(0, (int)std::ceil((-1 - x) / 8)), gx1 = std::min(GRID - 1, (int)std::floor((N - x) / 8));
		int gy0 = std::max(0, (int)std::ceil((-1 - y) / 8)), gy1 = std::min(GRID - 1, (int)std::floor((N - y) / 8));
		if (gx0 > gx1 || gy0 > gy1)
			continue;
		int x0 = (int)std::floor(x), y0 = (int)std::floor(y);
		float fx = (float)(x - x0), fy = (float)(y - y0);
		float w00 = wt * (1 - fx) * (1 - fy), w10 = wt * fx * (1 - fy), w01 = wt * (1 - fx) * fy, w11 = wt * fx * fy;
		int cx = x0 + PAD, cy = y0 + PAD; // padded texel of grid point (0, 0)
		int k0 = cx & 7, j0 = cx >> 3, k1 = (cx + 1) & 7, j1 = (cx + 1) >> 3;
		const int n = gx1 - gx0 + 1;
		for (int gy = gy0; gy <= gy1; gy++) {
			const float *__restrict a0 = A.phase_row(k0, cy + 8 * gy) + j0 + gx0;
			const float *__restrict a1 = A.phase_row(k1, cy + 8 * gy) + j1 + gx0;
			const float *__restrict b0 = A.phase_row(k0, cy + 8 * gy + 1) + j0 + gx0;
			const float *__restrict b1 = A.phase_row(k1, cy + 8 * gy + 1) + j1 + gx0;
			float *__restrict o = acc + gy * GRID_ROW + gx0;
			for (int i = 0; i < n; i++)
				o[i] += w00 * a0[i] + w10 * a1[i] + w01 * b0[i] + w11 * b1[i];
		}
	}
	for (int i = 0; i < GRID * GRID_ROW; i++)
		out[i] = (float)((2 * (double)acc[i] - wt_sum) / wfew);
}

Pose search_map(const std::vector<Pt> &pts, double wsum, const std::vector<float> &acq, double ls0,
		const std::atomic<bool> *stop)
{
	const Alpha A(acq);
	Scorer f{pts, wsum, A};
	const double c = maps::REF_N / 2.0;
	const double lo = ls0 + std::log(0.7), hi = ls0 + std::log(1.4);
	// the map's center at the ring's center
	std::vector<Pose> best;
	for (double sc : SCALES)
		for (int i = 0; i < 180; i++) {
			Pose p{i * PI / 90, ls0 + std::log(sc), c, c, 0};
			p.s = score_fast(pts, wsum, A, p);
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
	best.clear();
	float grid[GRID * GRID_ROW];
	for (double sc : {0.87, 1.0, 1.15})
		for (int i = 0; i < 60; i++) {
			if (stop && *stop)
				return top;
			const double th = i * PI / 30, lns = ls0 + std::log(sc);
			score_grid(few, wfew, A, th, lns, grid);
			for (int gy = 0; gy < GRID; gy++)
				for (int gx = 0; gx < GRID; gx++) {
					Pose p{th, lns, 96.0 + 32 * gx, 96.0 + 32 * gy, grid[gy * GRID_ROW + gx]};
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

void dump(const char *dir, const Request &req)
{
	static std::atomic<int> n{0};
	auto put = [](FILE *f, const void *p, size_t bytes) { fwrite(p, 1, bytes, f); };
	std::string base = std::string(dir) + "/";
	FILE *f = nullptr;
	if (fopen_s(&f, (base + "req-" + std::to_string(n++) + ".bin").c_str(), "wb") || !f)
		return;
	int N = FEAT_N, nm = (int)req.maps.size();
	put(f, &req.radius, sizeof req.radius);
	put(f, &req.scale, sizeof req.scale);
	put(f, &N, sizeof N);
	put(f, req.m.data(), req.m.size() * sizeof(float));
	put(f, req.w.data(), req.w.size() * sizeof(float));
	put(f, &nm, sizeof nm);
	for (auto &m : req.maps) {
		int len = m ? (int)m->uuid.size() : 0;
		put(f, &len, sizeof len);
		if (len)
			put(f, m->uuid.data(), len);
	}
	fclose(f);
	for (auto &m : req.maps) {
		if (!m)
			continue;
		std::string path = base + "shape-" + m->uuid + ".bin";
		FILE *g = nullptr;
		if (!fopen_s(&g, path.c_str(), "rb") && g) {
			fclose(g);
			continue;
		}
		if (fopen_s(&g, path.c_str(), "wb") || !g)
			continue;
		int len = (int)m->name.size();
		put(g, &len, sizeof len);
		put(g, m->name.data(), len);
		put(g, m->acq.data(), m->acq.size() * sizeof(float));
		fclose(g);
	}
}

} // namespace mapcover::acquire
