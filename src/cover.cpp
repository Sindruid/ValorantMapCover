// The Valorant Map Cover filter: the CPU side of data/minimap-cover.effect (which explains each
// pass), finding the minimap, your image, and the settings page's preview.
//
// Three layers, each with its own strength (0-100% in 10% steps), mixed together: the clean map
// (the minimap redrawn from a clean picture of the map: no teammates, no you, no vision cones, no
// markers), blend into the game, and your own image (a picture or animated GIF placed exactly over
// the minimap). Everything runs on the GPU and nothing stalls.
// Each frame:
//   1. the ~530x530 px around the minimap is copied into a small texture (the frame itself is drawn
//      straight to the output, never copied in full);
//   2. one pixel probes the minimap's thin light ring and folds the result into the previous state
//      (two 1x1 float textures, ping-pong): that is how the filter knows the minimap is on screen,
//      holds through flashes and menus, and animates in and out;
//   3. only if a layer needs them: the colors around the minimap (blend); where the map is, tracked
//      against the clean picture (a turn search, then two Gauss-Newton steps, all on tiny
//      textures); what sits on the map (icons) and reaches past it; the blurred shine-through;
//   4. the layers are drawn only inside the cover's bounding box.
//
// Which map: Valorant's log names it (maps.cpp); otherwise, or when the tracker can't find it, a
// search on the CPU (acquire.cpp) looks at a tiny copy of the minimap read back a few frames late.
//
// Finding the minimap at any size (Valorant's "Minimap Size"): every 15 frames a tiny pass is read
// back to the CPU a few frames late (no stall). Only when not confident (no minimap for a second, or
// a poor fit) does it score batches of other ring sizes and positions; a ring found twice in a row
// is taken and saved into the ring settings.
#include "cover.hpp"
#include "acquire.hpp"
#include "maps.hpp"
#include "picture.hpp"

#include <graphics/graphics.h>
#include <graphics/vec2.h>
#include <graphics/vec4.h>
#include <obs.h>
#include <plugin-support.h>
#include <util/platform.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace mapcover {

namespace {

#ifdef MAPCOVER_TEST_ID
constexpr const char *ID = "sindruid_minimap_cover_test";
constexpr const char *NAME = "Valorant Map Cover (plugin test)";
#else
constexpr const char *ID = "sindruid_minimap_cover";
constexpr const char *NAME = "Valorant Map Cover";
#endif

constexpr int NB = 48;      // boundary points (must match the effect)
constexpr int FEAT_N = 64;  // Feat pass (acquire::FEAT_N)
constexpr int NROT = 96, NCH = 8;
constexpr int GNT_W = 256, GNT_H = 64; // GNTerms (4 banks of 64x64); GNSum is 1/8 of it
constexpr double Q_GOOD = 0.42; // the effect's lock threshold
constexpr double DEF_SCALE = 0.0017601; // screen px per reference px, per px of ring radius (Valorant's default zoom)

// Finding the minimap (sizes in px at 1080p). Valorant's "Minimap Size" scales the ring; where it
// grows from is not assumed: the search covers ring radii 146-304 (about 0.7x-1.45x the default
// 210.5) and any top-left corner (center - radius) in x 10-32, y 24-70.
constexpr double DEF_R = 210.5;
constexpr int FIT_W = 80, FIT_H = 17;            // Fit pass size (must match the effect)
constexpr double COARSE_R0 = 146;                // coarse batch: radii COARSE_R0 + 2x, x < 80
constexpr double COARSE_TX[] = {10, 22};         // coarse batch: corner tile origins
constexpr double COARSE_TY[] = {24, 36, 48, 60}; // (4x4 corners, 3 px apart)
constexpr double SEARCH_W = 664, SEARCH_H = 704; // frame area the search needs

// The effect's parameters, in groups.
// clang-format off
enum Param {
	P_image, P_state_tex, P_bnd, P_bnd_prev, P_fill_tex, P_clean, P_blur_small, P_overlay,
	P_ref_col, P_ref_lum, P_ref_gn, P_ref_lo, P_rot_tex, P_pose_prev, P_pose_tex,
	P_gn_terms, P_fore_tex, P_grow_tex, P_own_tex, P_det_tex, P_gn_red,
	P_reg_origin, P_reg_size, P_src_size, P_centre, P_radius, P_k,
	P_fit_mode, P_fit_r0, P_fit_t0,
	P_dt, P_hold, P_bnd_alpha, P_box_origin, P_box_size, P_t,
	P_s_blend, P_s_mates, P_blur_mode, P_blur_px, P_blur_dir, P_blur_sig, P_detail, P_debug,
	P_s_img, P_img_size, P_img_scale, P_img_round, P_s_self,
	P_out_linear, P_have_clean,
	P_ref_n, P_seed, P_seed_on, P_reset, P_gn_photo, P_gn_final, P_fore_size, P_fore_cell, P_reach,
	P_COUNT
};
const char *PARAM_NAMES[P_COUNT] = {
	"image", "state_tex", "bnd", "bnd_prev", "fill_tex", "clean", "blur_small", "overlay",
	"ref_col", "ref_lum", "ref_gn", "ref_lo", "rot_tex", "pose_prev", "pose_tex",
	"gn_terms", "fore_tex", "grow_tex", "own_tex", "det_tex", "gn_red",
	"reg_origin", "reg_size", "src_size", "centre", "radius", "k",
	"fit_mode", "fit_r0", "fit_t0",
	"dt", "hold", "bnd_alpha", "box_origin", "box_size", "t",
	"s_blend", "s_mates", "blur_mode", "blur_px", "blur_dir", "blur_sig", "detail", "debug",
	"s_img", "img_size", "img_scale", "img_round", "s_self",
	"out_linear", "have_clean",
	"ref_n", "seed", "seed_on", "reset", "gn_photo", "gn_final", "fore_size", "fore_cell", "reach",
};
// clang-format on

// Decoding your image off the video thread: the newest request wins.
struct ImgJob {
	std::mutex mx;
	uint64_t want = 0;            // bumps with each new file
	bool ready = false;           // a result is waiting for tick
	std::string path;             // ... for this file
	std::shared_ptr<Picture> pic; // ... (null: no image)
};

// Decoders and map searches still running (they run plugin code, so unloading waits for them) and
// the request to stop.
std::atomic<int> decoders{0};
std::atomic<bool> stop_decoding{false};

// A CPU map search (acquire.cpp) off the video thread.
struct AcqJob {
	std::mutex mx;
	bool busy = false, ready = false;
	acquire::Result res;
};

// GPU time of each pass, for working on speed: on only when OBS starts with MAPCOVER_PROFILE=1
// (or =N). Each frame's timers are read 4 frames later (the GPU is done by then: nothing waits),
// and the averages go to the log every 60 frames (or N).
struct Prof {
	static constexpr int SLOTS = 4;
	struct Slot {
		gs_timer_range_t *range = nullptr;
		std::vector<std::pair<const char *, gs_timer_t *>> used;
		std::vector<gs_timer_t *> pool;
		bool live = false;
	};
	Slot slot[SLOTS];
	int cur = -1;
	std::vector<std::pair<std::string, std::pair<double, long>>> sum; // name -> total us, calls
	long frames = 0;
	long every = 60; // frames per report (MAPCOVER_PROFILE=N, N > 1)
};

struct Hyp { // a ring: radius and top-left corner (center - radius), px at 1080p
	double R = 0, tx = 0, ty = 0;
};

struct Batch { // one Fit pass in flight
	bool used = false;
	int mode = 0; // 0: just the state, 1: coarse search, 2: fine search around r0/tx/ty
	double r0 = 0, tx = 0, ty = 0, need = 0;
	long frame = 0;
};

struct Cover {
	obs_source_t *source = nullptr;

	// settings (UI thread writes, render thread reads; plain values, as OBS's own filters do)
	double s_blend = 1, s_mates = 0, s_img = 0;
	double map_scale = DEF_SCALE; // learned from the tracker (saved: right straight away next time)
	double blur = 12, smooth = 0.15, detail = 0, hold = 1.5;
	double img_scale = 1;
	bool img_round = true;
	double cx = 227.5, cy = 251.0, radius = DEF_R;
	bool debug = false, auto_fit = true;
	bool show_self = true; // your own icon shows through the clean map
	bool own_ran = false;  // the Own pass ran this frame

	double t = 0, pending = 0;
	std::atomic<bool> save_geo{false}, save_scale{false};

	// your image: update starts decoding it on a thread of its own (a big GIF takes a while);
	// tick (video thread) takes the result, makes the texture and plays an animation's frames.
	std::string img_path; // (update) the file asked for
	std::shared_ptr<struct ImgJob> img_job;
	std::shared_ptr<Picture> pic; // (video thread) what's shown
	gs_texture_t *img_tex = nullptr;
	size_t img_frame = 0;
	double img_t = 0;

	// GPU objects (made in create, under the graphics context)
	gs_effect_t *effect = nullptr;
	gs_eparam_t *p[P_COUNT] = {};
	gs_texrender_t *region = nullptr, *clean = nullptr, *fit_tr = nullptr, *fill_tr = nullptr, *feat_tr = nullptr,
		       *rot_tr = nullptr, *gn_terms = nullptr, *fore_tr = nullptr, *grow_tr = nullptr, *own_tr = nullptr, *det_tr = nullptr,
		       *gn_red = nullptr;
	gs_texrender_t *btex[5] = {};
	gs_texrender_t *state[2] = {}, *bnd[2] = {}, *pose[2] = {}, *pose_tmp[2] = {};
	gs_stagesurf_t *stage[3] = {}, *feat_stage = nullptr;
	int cur = 0, bcur = 0, pcur = 0;

	// the clean picture of the map on the GPU
	gs_texture_t *ref_col = nullptr, *ref_lum = nullptr, *ref_gn[3] = {};
	std::string ref_uuid, ref_name;
	std::shared_ptr<maps::Shape> ref_shape; // its shape, for the CPU search
	uint64_t map_epoch = ~0ull;             // maps::current()'s, last seen
	std::string seen_uuid;                  // what Valorant's log says
	std::string override_uuid;              // the CPU search found another map (a recording, another PC)

	// tracking (graphics thread)
	bool pose_init = false, reset_next = true, seed_next = false;
	float seed[4] = {};
	std::string seed_uuid;  // the map the seed is for
	double reset_at = 0;    // (s) the last reset or seed
	double locked_at = -1e9; // (s) when the tracker was last seen locked
	double steady_since = -1; // (s) locked and matching well since
	int acq_tries = 0;
	double next_acq = 0;
	bool feat_staged = false;
	long feat_frame = 0;
	std::shared_ptr<AcqJob> acq_job;
	acquire::Result acq_held; // a search's result that came in while the ring was being re-confirmed
	double acq_held_at = -1;  // (s) when it came in; < 0: none
	float rb_pose[3][4] = {}; // read back: the pose, its speed and match, the lock
	bool rb_pose_ok = false;

	// this frame
	double ccx = 0, ccy = 0, cR = 0, ck = 1;
	uint32_t sw = 0, sh = 0;
	bool have_region = false;
	double rx = 0, ry = 0, rw = 0, rh = 0;
	bool cleaned = false, tracking = false, filled = false;
	double fill_w = 0, fill_h = 0; // the size fill_tr was made at
	uint32_t last_sw = 0, last_sh = 0;
	double fore_cell = 8;
	int blur_mode = 0;
	gs_texture_t *blur_tex = nullptr;

	// finding the minimap
	long frame = 0, next_fit = 0;
	long adopted = -1;
	size_t batch_i = 0;
	int slot_next = 0;
	Batch slots[3];
	bool has_cand = false, has_confirm = false;
	Hyp cand, confirm;
	double need = 0.7;
	std::vector<std::pair<double, double>> order; // coarse corner tiles, nearest first
	int rb_on = -1;                               // the state read back: minimap on (1), off (0), not known (-1)
	double rb_absent = 0, rb_fit = -1;
	bool searching = false;

	// for the settings page (any thread)
	mutable std::mutex status_mx;
	CoverStatus status;
	uint64_t status_ns = 0; // (status_mx) when the filter last drew

	// the settings page's preview (cover_snapshot)
	gs_texrender_t *snap_tr = nullptr;
	gs_stagesurf_t *snap_stage = nullptr;
	std::atomic<bool> snap_want{false};
	bool snap_staged = false;
	long snap_frame = 0;
	std::condition_variable snap_cv;
	std::vector<uint8_t> snap_buf; // (status_mx)
	uint64_t snap_seq = 0;         // (status_mx) bumps with each new picture

	std::unique_ptr<Prof> prof; // (graphics thread) MAPCOVER_PROFILE
};

// ------------------------------------------------------------------ profiling

gs_timer_t *prof_start(Cover *d, const char *name)
{
	Prof *p = d->prof.get();
	if (!p || p->cur < 0)
		return nullptr;
	Prof::Slot &s = p->slot[p->cur];
	gs_timer_t *t = nullptr;
	if (s.used.size() < s.pool.size()) {
		t = s.pool[s.used.size()];
	} else {
		t = gs_timer_create();
		if (!t)
			return nullptr;
		s.pool.push_back(t);
	}
	s.used.push_back({name, t});
	gs_timer_begin(t);
	return t;
}

void prof_stop(gs_timer_t *t)
{
	if (t)
		gs_timer_end(t);
}

void prof_harvest(Prof *p, Prof::Slot &s)
{
	bool disjoint = true;
	uint64_t freq = 0;
	if (gs_timer_range_get_data(s.range, &disjoint, &freq) && !disjoint && freq) {
		for (auto &[name, t] : s.used) {
			uint64_t ticks = 0;
			if (!gs_timer_get_data(t, &ticks))
				continue;
			double us = ticks * 1e6 / (double)freq;
			auto it = std::find_if(p->sum.begin(), p->sum.end(), [&](auto &e) { return e.first == name; });
			if (it == p->sum.end())
				p->sum.push_back({name, {us, 1}});
			else
				it->second.first += us, it->second.second++;
		}
		p->frames++;
	}
	s.used.clear();
	s.live = false;
}

void prof_log(Prof *p)
{
	if (!p->frames)
		return;
	auto rows = p->sum;
	std::sort(rows.begin(), rows.end(), [](auto &a, auto &b) { return a.second.first > b.second.first; });
	double total = 0;
	for (auto &r : rows)
		total += r.second.first;
	obs_log(LOG_INFO, "profile: %ld frames, %.1f us of GPU per frame", p->frames, total / p->frames);
	for (auto &r : rows)
		obs_log(LOG_INFO, "profile:   %-16s %5.1f calls %7.1f us", r.first.c_str(),
			r.second.second / (double)p->frames, r.second.first / p->frames);
	p->sum.clear();
	p->frames = 0;
}

// Once per frame, before its first pass: the slot 4 frames back is read, and this frame's starts.
void prof_frame(Cover *d)
{
	Prof *p = d->prof.get();
	if (!p)
		return;
	if (p->cur >= 0)
		gs_timer_range_end(p->slot[p->cur].range);
	p->cur = (p->cur + 1) % Prof::SLOTS;
	Prof::Slot &s = p->slot[p->cur];
	if (s.live)
		prof_harvest(p, s);
	if (!s.range)
		s.range = gs_timer_range_create();
	gs_timer_range_begin(s.range);
	s.live = true;
	if (p->frames >= p->every)
		prof_log(p);
}

void prof_free(Cover *d)
{
	Prof *p = d->prof.get();
	if (!p)
		return;
	if (p->cur >= 0)
		gs_timer_range_end(p->slot[p->cur].range);
	for (auto &s : p->slot) {
		for (auto t : s.pool)
			gs_timer_destroy(t);
		gs_timer_range_destroy(s.range);
	}
	d->prof.reset();
}

void set_vec2(gs_eparam_t *p, double x, double y)
{
	vec2 v;
	vec2_set(&v, (float)x, (float)y);
	gs_effect_set_vec2(p, &v);
}

void set_tex(gs_eparam_t *p, gs_texrender_t *tr)
{
	gs_effect_set_texture(p, gs_texrender_get_texture(tr));
}

std::string effect_text()
{
	char *path = obs_module_file("minimap-cover.effect");
	std::string code;
	if (path) {
		// Read as text and compile with gs_effect_create: gs_effect_create_from_file caches by path
		// for the whole session.
		char *s = os_quick_read_utf8_file(path);
		if (s)
			code = s;
		bfree(s);
		bfree(path);
	}
	return code;
}

// ------------------------------------------------------------------ GPU objects

void make_gfx(Cover *d)
{
	std::string code = effect_text();
	char *path = obs_module_file("minimap-cover.effect");
	char *errors = nullptr;
	obs_enter_graphics();
	if (!code.empty())
		d->effect = gs_effect_create(code.c_str(), path ? path : "minimap-cover.effect", &errors);
	auto tr = [](gs_color_format f) {
		return gs_texrender_create(f, GS_ZS_NONE);
	};
	d->region = tr(GS_RGBA);
	d->clean = tr(GS_RGBA);
	d->fit_tr = tr(GS_RGBA32F);
	d->fill_tr = tr(GS_RGBA);
	d->feat_tr = tr(GS_RGBA);
	d->rot_tr = tr(GS_RGBA32F);
	d->gn_terms = tr(GS_RGBA32F);
	d->gn_red = tr(GS_RGBA32F);
	d->det_tr = tr(GS_RGBA16F);
	d->fore_tr = tr(GS_RGBA16F); // (icon, your icon found, its center's offset in px)
	d->grow_tr = tr(GS_RGBA16F);
	d->own_tr = tr(GS_RGBA16F); // (0, your icon found, its center's offset in px)
	for (auto &b : d->btex) // 1/2, 1/4, 1/8 copies, then the two Gaussian passes
		b = tr(GS_RGBA);
	for (int i = 0; i < 2; i++) {
		d->state[i] = tr(GS_RGBA32F);
		d->bnd[i] = tr(GS_RGBA32F);
		d->pose[i] = tr(GS_RGBA32F);
		d->pose_tmp[i] = tr(GS_RGBA32F);
	}
	for (auto &s : d->stage)
		s = gs_stagesurface_create(FIT_W, FIT_H, GS_RGBA32F);
	d->feat_stage = gs_stagesurface_create(FEAT_N, FEAT_N, GS_RGBA);
	d->snap_tr = tr(GS_RGBA);
	d->snap_stage = gs_stagesurface_create(2 * SNAP, SNAP, GS_RGBA);
	if (d->effect) {
		for (int i = 0; i < P_COUNT; i++)
			d->p[i] = gs_effect_get_param_by_name(d->effect, PARAM_NAMES[i]);
	}
	const char *prof = getenv("MAPCOVER_PROFILE");
	if (prof && *prof && strcmp(prof, "0") != 0) {
		d->prof = std::make_unique<Prof>();
		long n = atol(prof);
		if (n > 1)
			d->prof->every = n;
	}
	obs_leave_graphics();
	if (!d->effect)
		obs_log(LOG_WARNING, "could not load minimap-cover.effect%s%s", errors ? ": " : "",
			errors ? errors : "");
	bfree(errors);
	bfree(path);
}

void free_gfx(Cover *d)
{
	obs_enter_graphics();
	prof_free(d);
	gs_effect_destroy(d->effect);
	gs_texrender_t *list[] = {d->region,   d->clean,  d->fit_tr,  d->fill_tr, d->feat_tr, d->rot_tr,
				  d->gn_terms, d->gn_red, d->fore_tr, d->grow_tr, d->own_tr, d->det_tr};
	for (auto t : list)
		gs_texrender_destroy(t);
	for (auto t : d->btex)
		gs_texrender_destroy(t);
	for (int i = 0; i < 2; i++) {
		gs_texrender_destroy(d->state[i]);
		gs_texrender_destroy(d->bnd[i]);
		gs_texrender_destroy(d->pose[i]);
		gs_texrender_destroy(d->pose_tmp[i]);
	}
	gs_texture_destroy(d->ref_col);
	gs_texture_destroy(d->ref_lum);
	for (auto t : d->ref_gn)
		gs_texture_destroy(t);
	gs_stagesurface_destroy(d->feat_stage);
	for (auto s : d->stage)
		gs_stagesurface_destroy(s);
	gs_texrender_destroy(d->snap_tr);
	gs_stagesurface_destroy(d->snap_stage);
	if (d->img_tex) {
		gs_texture_destroy(d->img_tex);
		d->img_tex = nullptr;
	}
	obs_leave_graphics();
}

// Your image: decoded on a thread of its own; "" for none. (update: UI or video thread)
void request_image(Cover *d, const std::string &path)
{
	auto job = d->img_job;
	uint64_t n;
	{
		std::lock_guard<std::mutex> g(job->mx);
		n = ++job->want;
		if (path.empty()) {
			job->ready = true, job->path.clear(), job->pic = nullptr;
			return;
		}
	}
	decoders++;
	std::thread([job, path, n] {
		auto pic = std::make_shared<Picture>(decode_picture(path, &stop_decoding));
		if (!pic->ok() && !stop_decoding)
			obs_log(LOG_WARNING, "couldn't load the image %s: %s", path.c_str(), pic->error.c_str());
		{
			std::lock_guard<std::mutex> g(job->mx);
			if (job->want == n)
				job->ready = true, job->path = path, job->pic = pic;
		}
		decoders--;
	}).detach();
}

// tick: a newly decoded image becomes the texture; an animation moves on.
void tick_image(Cover *d, double seconds)
{
	bool fresh = false;
	std::shared_ptr<Picture> pic;
	std::string path;
	{
		std::lock_guard<std::mutex> g(d->img_job->mx);
		if (d->img_job->ready) {
			fresh = true;
			d->img_job->ready = false;
			pic = d->img_job->pic, path = d->img_job->path;
		}
	}
	if (fresh) {
		bool ok = pic && pic->ok();
		obs_enter_graphics();
		if (d->img_tex)
			gs_texture_destroy(d->img_tex);
		d->img_tex = nullptr;
		if (ok) {
			const uint8_t *px = pic->frames[0].data();
			d->img_tex = gs_texture_create((uint32_t)pic->w, (uint32_t)pic->h, GS_BGRA, 1, &px,
						       pic->frames.size() > 1 ? GS_DYNAMIC : 0);
		}
		obs_leave_graphics();
		d->pic = d->img_tex ? pic : nullptr;
		d->img_frame = 0, d->img_t = 0;
		std::lock_guard<std::mutex> g(d->status_mx);
		d->status.img_ok = path.empty() || d->img_tex != nullptr;
		d->status.img_too_big = !d->status.img_ok && pic && pic->too_big;
		d->status.img_w = d->pic ? d->pic->w : 0, d->status.img_h = d->pic ? d->pic->h : 0;
		d->status.img_file = path;
		return;
	}
	if (!d->pic || d->pic->frames.size() < 2 || !d->img_tex)
		return;
	size_t was = d->img_frame;
	d->img_t += seconds;
	for (int guard = 0; guard < 1000 && d->img_t >= d->pic->delays[d->img_frame]; guard++) {
		d->img_t -= d->pic->delays[d->img_frame];
		d->img_frame = (d->img_frame + 1) % d->pic->frames.size();
	}
	if (d->img_frame != was) {
		obs_enter_graphics();
		gs_texture_set_image(d->img_tex, d->pic->frames[d->img_frame].data(), (uint32_t)d->pic->w * 4, false);
		obs_leave_graphics();
	}
}

bool image_on(Cover *d)
{
	return d->s_img > 0 && d->img_tex;
}

bool any_layer(Cover *d)
{
	return d->s_blend + d->s_mates > 0 || image_on(d) || d->debug;
}

// The clean map shows (a full blend covers it: then nothing is tracked).
bool track_wanted(Cover *d)
{
	return d->s_mates > 0 && d->s_blend < 1;
}

// How far the image reaches from the ring's center (px), 0 without one.
double image_reach(Cover *d)
{
	return image_on(d) ? (d->cR + 5 * d->ck) * d->img_scale + 2 * d->ck : 0;
}

// The disc's box (the minimap plus the blend's feather, or your image if it's bigger), in source pixels.
void cover_box(Cover *d, double &bx0, double &by0, double &bx1, double &by1)
{
	double half = std::max(d->cR + 27 * d->ck, image_reach(d));
	bx0 = std::floor(d->ccx - half), by0 = std::floor(d->ccy - half);
	bx1 = std::ceil(d->ccx + half), by1 = std::ceil(d->ccy + half);
}

// The preview picture's square: the box, kept inside the frame (at the default size the box pokes
// out left).
void snap_square(Cover *d, double &x0, double &y0, double &side)
{
	double bx0, by0, bx1, by1;
	cover_box(d, bx0, by0, bx1, by1);
	side = std::max(bx1 - bx0, by1 - by0);
	x0 = std::clamp(bx0, 0.0, std::max(0.0, (double)d->sw - side));
	y0 = std::clamp(by0, 0.0, std::max(0.0, (double)d->sh - side));
}

// ------------------------------------------------------------------ helpers

void target_size(Cover *d, uint32_t &w, uint32_t &h)
{
	obs_source_t *target = obs_filter_get_target(d->source);
	w = target ? obs_source_get_base_width(target) : 0;
	h = target ? obs_source_get_base_height(target) : 0;
}

// Draw the unfiltered source. A filter being removed loses its parent while it may still be drawing
// (skip_video_filter then reads a null parent), so check right before.
void skip(Cover *d)
{
	if (!obs_filter_get_parent(d->source) || !obs_filter_get_target(d->source))
		return;
	obs_source_skip_video_filter(d->source);
}

// Copy the frame around the minimap into d->region, as plain sRGB values.
bool copy_region(Cover *d, double rx, double ry, double rw, double rh)
{
	gs_timer_t *pt = prof_start(d, "Copy");
	gs_texrender_reset(d->region);
	if (!gs_texrender_begin(d->region, (uint32_t)rw, (uint32_t)rh)) {
		prof_stop(pt);
		return false;
	}
	bool lin = gs_get_linear_srgb();
	bool fb = gs_framebuffer_srgb_enabled();
	gs_set_linear_srgb(false);
	gs_enable_framebuffer_srgb(false);
	vec4 clear;
	vec4_zero(&clear);
	gs_clear(GS_CLEAR_COLOR, &clear, 0.0f, 0);
	gs_ortho((float)rx, (float)(rx + rw), (float)ry, (float)(ry + rh), -100.0f, 100.0f);
	gs_blend_state_push();
	gs_enable_blending(false);
	skip(d);
	gs_blend_state_pop();
	gs_set_linear_srgb(lin);
	gs_enable_framebuffer_srgb(fb);
	gs_texrender_end(d->region);
	prof_stop(pt);
	return true;
}

// OBS clears every effect parameter when a technique ends, so each pass sets these again.
void set_common(Cover *d)
{
	set_tex(d->p[P_image], d->region);
	set_vec2(d->p[P_reg_origin], d->rx, d->ry);
	set_vec2(d->p[P_reg_size], d->rw, d->rh);
	set_vec2(d->p[P_src_size], d->sw, d->sh);
	set_vec2(d->p[P_centre], d->ccx, d->ccy);
	gs_effect_set_float(d->p[P_radius], (float)d->cR);
	gs_effect_set_float(d->p[P_k], (float)d->ck);
	gs_effect_set_float(d->p[P_s_mates], track_wanted(d) ? (float)d->s_mates : 0.0f);
	gs_effect_set_float(d->p[P_s_self], d->show_self ? 1.0f : 0.0f);
}

void clear_tr(gs_texrender_t *tr, uint32_t w, uint32_t h)
{
	gs_texrender_reset(tr);
	if (!gs_texrender_begin(tr, w, h))
		return;
	vec4 zero;
	vec4_zero(&zero);
	gs_clear(GS_CLEAR_COLOR, &zero, 0.0f, 0);
	gs_texrender_end(tr);
}

// Render one technique into a texrender of w x h pixels.
template<class F> bool pass_draw(Cover *d, gs_texrender_t *tr, double w, double h, const char *tech, F &&extra)
{
	gs_texrender_reset(tr);
	if (!gs_texrender_begin(tr, (uint32_t)w, (uint32_t)h))
		return false;
	gs_ortho(0.0f, (float)w, 0.0f, (float)h, -100.0f, 100.0f);
	gs_blend_state_push();
	gs_enable_blending(false);
	set_common(d);
	extra();
	while (gs_effect_loop(d->effect, tech))
		gs_draw_sprite(nullptr, 0, (uint32_t)w, (uint32_t)h);
	gs_blend_state_pop();
	gs_texrender_end(tr);
	return true;
}
template<class F> bool pass(Cover *d, gs_texrender_t *tr, double w, double h, const char *tech, F &&extra)
{
	gs_timer_t *pt = prof_start(d, tech);
	bool ok = pass_draw(d, tr, w, h, tech, extra);
	prof_stop(pt);
	return ok;
}
bool pass(Cover *d, gs_texrender_t *tr, double w, double h, const char *tech)
{
	return pass(d, tr, w, h, tech, [] {});
}

void update_state(Cover *d, double dt)
{
	gs_texrender_t *prev = d->state[d->cur];
	if (pass(d, d->state[1 - d->cur], 1, 1, "Detect", [&] {
		    set_tex(d->p[P_state_tex], prev);
		    set_tex(d->p[P_det_tex], d->det_tr);
		    gs_effect_set_float(d->p[P_dt], (float)dt);
		    gs_effect_set_float(d->p[P_hold], (float)d->hold);
	    }))
		d->cur = 1 - d->cur;
}

// Colors just outside the minimap (row 0), gliding from last frame's toward this frame's.
void update_boundary(Cover *d, double dt)
{
	gs_texrender_t *prev = d->bnd[d->bcur];
	if (pass(d, d->bnd[1 - d->bcur], NB, 2, "Boundary", [&] {
		    set_tex(d->p[P_bnd_prev], prev);
		    gs_effect_set_float(d->p[P_bnd_alpha],
					d->smooth > 0 ? (float)(1.0 - std::exp(-dt / d->smooth)) : 1.0f);
	    }))
		d->bcur = 1 - d->bcur;
}

// ------------------------------------------------------------------ finding the minimap

// One hypothesis of a Fit batch (pixel x, y), in px at 1080p (same maths as PSFit).
Hyp fit_hyp(const Batch &m, int x, int y)
{
	if (m.mode == 1)
		return {m.r0 + 2.0 * x, m.tx + 3.0 * (y % 4), m.ty + 3.0 * (y / 4)};
	return {m.r0 + (x % 8) - 3.5, m.tx + (x / 8) - 3.5, m.ty + y - 7.5};
}

void adopt(Cover *d, const Hyp &h)
{
	auto q = [](double v) {
		return std::floor(v * 4 + 0.5) / 4;
	};
	double nR = q(h.R), ncx = q(h.tx + h.R), ncy = q(h.ty + h.R);
	bool big = std::abs(ncx - d->cx) > 6.0 || std::abs(ncy - d->cy) > 6.0 || std::abs(nR - d->radius) > 3.0;
	d->radius = nR;
	d->cx = ncx;
	d->cy = ncy;
	d->save_geo = true;
	d->has_cand = d->has_confirm = false;
	d->order.clear();
	// Batches and state still in flight describe the old ring: wait for fresh ones.
	d->adopted = d->frame;
	d->rb_on = -1;
	d->rb_fit = -1;
	if (big) {
		d->reset_next = true;
		d->acq_held_at = -1; // a search's result for the old ring is stale
	}
	obs_log(LOG_INFO, "minimap found at center %.2f, %.2f radius %.2f (1080p px)", d->cx, d->cy, d->radius);
}

// Sub-pixel peak of three samples (parabola), as an offset in -0.5..0.5.
double peak(const float *zm, float z0, const float *zp)
{
	if (!zm || !zp)
		return 0;
	double den = *zm - 2.0 * z0 + *zp;
	if (den >= 0)
		return 0;
	return std::clamp(0.5 * (*zm - *zp) / den, -0.5, 0.5);
}

void tracking_readback(Cover *d);

// A finished batch: the state, how well the current ring fits, the tracking, and the best hypothesis.
void read_slot(Cover *d, int i)
{
	Batch m = d->slots[i];
	d->slots[i].used = false;
	uint8_t *base = nullptr;
	uint32_t pitch = 0;
	if (!gs_stagesurface_map(d->stage[i], &base, &pitch))
		return;
	auto row = [&](int y) {
		return reinterpret_cast<const float *>(base + (size_t)y * pitch);
	};
	bool stale = d->adopted >= 0 && m.frame <= d->adopted;
	if (!stale) {
		const float *r = row(16);
		d->rb_on = r[0] > 0.5f ? 1 : 0;
		d->rb_absent = r[1];
		d->rb_fit = r[4];
		memcpy(d->rb_pose, r + 8, sizeof(d->rb_pose));
		d->rb_pose_ok = d->tracking;
		tracking_readback(d);
	}
	int bx = 0, by = 0;
	double bs = -1;
	std::vector<float> z, sv;
	if (m.mode == 1 && !stale) {
		double best = -1;
		for (int y = 0; y < 16; y++) {
			const float *r = row(y);
			for (int x = 0; x < FIT_W; x++) {
				const float *o = r + x * 4;
				double key = o[0] + 0.25 * o[1] + 0.2 * o[2];
				if (key > best) {
					best = key;
					bx = x;
					by = y;
					bs = o[0];
				}
			}
		}
	} else if (m.mode == 2 && !stale) {
		// Many neighboring fits hit every probe; of those, the one with the most contrast exactly on
		// the ring is the center of the line.
		z.resize(16 * 64);
		sv.resize(16 * 64);
		for (int y = 0; y < 16; y++) {
			const float *r = row(y);
			for (int x = 0; x < 64; x++) {
				sv[y * 64 + x] = r[x * 4];
				z[y * 64 + x] = r[x * 4 + 2];
				bs = std::max(bs, (double)r[x * 4]);
			}
		}
		double bz = -1;
		for (int j = 0; j < 16 * 64; j++)
			if (sv[j] >= bs - 0.04 && z[j] > bz) {
				bz = z[j];
				bx = j % 64;
				by = j / 64;
			}
	}
	gs_stagesurface_unmap(d->stage[i]);
	if (m.mode == 0 || stale || !d->auto_fit)
		return;

	Hyp h = fit_hyp(m, bx, by);
	if (m.mode == 1) {
		// Coarse: something ring-like; look closer next.
		if (bs >= 0.5 && !d->has_cand) {
			d->cand = h;
			d->has_cand = true;
			d->has_confirm = false;
			d->need = 0.7;
		}
	} else if (bs >= m.need) {
		int j = by * 64 + bx, xr = bx % 8, xt = bx / 8;
		h.R += peak(xr > 0 ? &z[j - 1] : nullptr, z[j], xr < 7 ? &z[j + 1] : nullptr);
		h.tx += peak(xt > 0 ? &z[j - 8] : nullptr, z[j], xt < 7 ? &z[j + 8] : nullptr);
		h.ty += peak(by > 0 ? &z[j - 64] : nullptr, z[j], by < 15 ? &z[j + 64] : nullptr);
		// Take it only when two batches on different frames agree (a moment of clutter can look
		// like a ring once, not twice in the same place).
		const Hyp &c = d->confirm;
		if (d->has_confirm && std::abs(c.R - h.R) <= 1.5 && std::abs(c.tx - h.tx) <= 1.5 &&
		    std::abs(c.ty - h.ty) <= 1.5) {
			if (std::abs(h.R - d->radius) > 0.5 || std::abs(h.tx + h.R - d->cx) > 0.5 ||
			    std::abs(h.ty + h.R - d->cy) > 0.5) {
				adopt(d, h);
			} else {
				d->has_cand = d->has_confirm = false;
			}
		} else {
			d->cand = d->confirm = h;
			d->has_cand = d->has_confirm = true;
		}
	} else {
		d->has_cand = d->has_confirm = false;
	}
}

// Coarse batches, the one around the current ring first.
void coarse_order(Cover *d)
{
	double tx0 = d->cx - d->radius, ty0 = d->cy - d->radius;
	d->order.clear();
	for (double tx : COARSE_TX)
		for (double ty : COARSE_TY)
			d->order.push_back({tx, ty});
	std::stable_sort(d->order.begin(), d->order.end(), [&](const auto &a, const auto &b) {
		return std::abs(a.first + 4.5 - tx0) + std::abs(a.second + 4.5 - ty0) <
		       std::abs(b.first + 4.5 - tx0) + std::abs(b.second + 4.5 - ty0);
	});
	d->batch_i = 0;
}

// While the minimap is seen and the ring fits, this costs one 80x17 pass and one read-back every 15
// frames (also with "find it by itself" off: the settings page shows whether the minimap is seen).
// Batches of other sizes and positions run only when finding it by itself and not confident: the
// minimap has not been seen for a second (size changed, or simply not on screen), or it is seen
// but the ring fits poorly (checked twice a second).
bool plan_fit(Cover *d, Batch &m)
{
	d->frame++;
	for (int i = 0; i < 3; i++)
		if (d->slots[i].used && d->frame - d->slots[i].frame >= 2)
			read_slot(d, i);
	d->searching = d->auto_fit && d->rb_on == 0 && d->rb_absent > 1.0;
	if (d->frame < d->next_fit)
		return false;
	m = Batch();
	if (d->auto_fit && d->has_cand) {
		d->next_fit = d->frame + 2;
		m.mode = 2;
		m.r0 = d->cand.R, m.tx = d->cand.tx, m.ty = d->cand.ty, m.need = d->need;
	} else if (d->searching) {
		d->next_fit = d->frame + 3;
		if (d->order.empty())
			coarse_order(d);
		auto b = d->order[d->batch_i];
		d->batch_i = (d->batch_i + 1) % d->order.size();
		m.mode = 1;
		m.r0 = COARSE_R0, m.tx = b.first, m.ty = b.second;
	} else if (d->auto_fit && d->rb_on == 1 && d->rb_fit >= 0 && d->rb_fit < 0.85) {
		d->next_fit = d->frame + 30;
		d->need = std::max(0.75, d->rb_fit + 0.1);
		m.mode = 2;
		m.r0 = d->radius, m.tx = d->cx - d->radius, m.ty = d->cy - d->radius, m.need = d->need;
	} else {
		d->next_fit = d->frame + 15;
		m.mode = 0;
	}
	return true;
}

void fit_pass(Cover *d, Batch &m)
{
	int i = d->slot_next;
	if (d->slots[i].used)
		read_slot(d, i);
	gs_timer_t *pt = prof_start(d, "Fit");
	gs_texrender_reset(d->fit_tr);
	if (!gs_texrender_begin(d->fit_tr, FIT_W, FIT_H)) {
		prof_stop(pt);
		return;
	}
	gs_ortho(0.0f, (float)FIT_W, 0.0f, (float)FIT_H, -100.0f, 100.0f);
	gs_blend_state_push();
	gs_enable_blending(false);
	set_common(d);
	set_tex(d->p[P_state_tex], d->state[d->cur]);
	gs_effect_set_texture(d->p[P_pose_tex], d->tracking ? gs_texrender_get_texture(d->pose[d->pcur]) : nullptr);
	gs_effect_set_float(d->p[P_fit_mode], (float)m.mode);
	gs_effect_set_float(d->p[P_fit_r0], (float)(m.r0 * d->ck));
	set_vec2(d->p[P_fit_t0], m.tx * d->ck, m.ty * d->ck);
	while (gs_effect_loop(d->effect, "Fit"))
		gs_draw_sprite(nullptr, 0, FIT_W, FIT_H);
	gs_blend_state_pop();
	gs_texrender_end(d->fit_tr);
	gs_stage_texture(d->stage[i], gs_texrender_get_texture(d->fit_tr));
	prof_stop(pt);
	m.frame = d->frame;
	m.used = true;
	d->slots[i] = m;
	d->slot_next = (i + 1) % 3;
}

// The region with the clean map drawn in (for the blend's blur), or the region itself.
gs_texture_t *clean_tex(Cover *d)
{
	return gs_texrender_get_texture(d->cleaned ? d->clean : d->region);
}

// ------------------------------------------------------------------ the map

double now_sec()
{
	return (double)os_gettime_ns() * 1e-9;
}

void drop_ref(Cover *d)
{
	gs_texture_destroy(d->ref_col);
	gs_texture_destroy(d->ref_lum);
	d->ref_col = d->ref_lum = nullptr;
	for (auto &t : d->ref_gn) {
		gs_texture_destroy(t);
		t = nullptr;
	}
	d->ref_uuid.clear();
	d->ref_name.clear();
	d->ref_shape.reset();
}

gs_texture_t *half_tex(int n, const std::vector<uint16_t> &px)
{
	if (px.size() != (size_t)n * n * 4)
		return nullptr;
	const uint8_t *data = reinterpret_cast<const uint8_t *>(px.data());
	return gs_texture_create((uint32_t)n, (uint32_t)n, GS_RGBA16F, 1, &data, 0);
}

// The map's picture onto the GPU (once per map: a few MB).
bool upload_ref(Cover *d, const maps::RefMap &r)
{
	drop_ref(d);
	std::vector<const uint8_t *> levels;
	for (auto &l : r.col)
		levels.push_back(l.data());
	d->ref_col = gs_texture_create(maps::REF_N, maps::REF_N, GS_BGRA, (uint32_t)levels.size(), levels.data(), 0);
	d->ref_lum = half_tex(maps::REF_N, r.lum);
	for (int i = 0; i < 3; i++)
		d->ref_gn[i] = half_tex(r.gn_n[i], r.gn[i]);
	if (!d->ref_col || !d->ref_lum || !d->ref_gn[0] || !d->ref_gn[1] || !d->ref_gn[2]) {
		drop_ref(d);
		obs_log(LOG_WARNING, "couldn't put the minimap of %s on the GPU", r.name.c_str());
		return false;
	}
	d->ref_uuid = r.uuid;
	d->ref_name = r.name;
	auto sh = std::make_shared<maps::Shape>();
	sh->uuid = r.uuid, sh->name = r.name, sh->acq = r.acq;
	d->ref_shape = sh;
	return true;
}

// The map to draw: what the CPU search found by looking, else what Valorant's log says. A new map
// starts the tracking again. Until its picture is ready the last one stays (in the menu or the
// Range, which have none, there's no minimap to draw anyway).
void choose_map(Cover *d)
{
	uint64_t ep = 0;
	std::string log_uuid = maps::current(&ep);
	if (ep != d->map_epoch) {
		d->map_epoch = ep;
		d->seen_uuid = log_uuid;
		d->override_uuid.clear(); // a new map in the log beats one found by looking
	}
	const std::string &want = d->override_uuid.empty() ? d->seen_uuid : d->override_uuid;
	if (want.empty() || want == d->ref_uuid)
		return;
	auto r = maps::get(want);
	if (r && upload_ref(d, *r)) {
		d->reset_next = true;
		d->acq_tries = 0;
		obs_log(LOG_INFO, "clean map: %s", r->name.c_str());
	}
}

void set_seed(Cover *d, float reset, float seed_on)
{
	vec4 v;
	vec4_set(&v, d->seed[0], d->seed[1], d->seed[2], d->seed[3]);
	gs_effect_set_vec4(d->p[P_seed], &v);
	gs_effect_set_float(d->p[P_seed_on], seed_on);
	gs_effect_set_float(d->p[P_reset], reset);
}

// Where the map is: the turn search (Rot, Pick), then two Gauss-Newton steps on ever sharper
// pictures (GNTerms, GNSum, GNSolve; the last also filters over time). prepare() runs them in levels
// with the other passes: track_begin and Rot, Pick, the first step, the second step with Fore and
// Grow (see the effect's "Speed").
struct Track {
	float reset = 0, seed_on = 0;
	gs_texrender_t *prev = nullptr; // last frame's pose
	double dt = 0;
};

void track_common(Cover *d, const Track &t)
{
	set_tex(d->p[P_pose_prev], t.prev);
	set_seed(d, t.reset, t.seed_on);
	gs_effect_set_float(d->p[P_dt], (float)t.dt);
	gs_effect_set_float(d->p[P_ref_n], (float)maps::REF_N);
}

Track track_begin(Cover *d, double dt)
{
	Track t;
	t.dt = dt;
	double now = now_sec();
	if (!d->pose_init) {
		clear_tr(d->pose[d->pcur], 4, 1);
		d->pose_init = true;
	}
	bool seed_ok = d->seed_next && d->seed_uuid == d->ref_uuid;
	float &reset = t.reset, &seed_on = t.seed_on;
	if (d->reset_next) {
		if (!seed_ok) {
			d->seed[0] = 0;
			d->seed[1] = (float)std::log(d->map_scale * d->cR);
			d->seed[2] = d->seed[3] = maps::REF_N / 2.0f;
		}
		reset = seed_on = 1;
		d->reset_next = false;
		d->seed_next = false;
		d->reset_at = now;
		d->locked_at = -1e9;
		d->steady_since = -1;
	} else if (seed_ok) {
		seed_on = 1;
		d->seed_next = false;
		d->reset_at = now;
	}
	t.prev = d->pose[d->pcur];
	return t;
}

void track_rot(Cover *d, const Track &t)
{
	pass(d, d->rot_tr, NROT, NCH, "Rot", [&] {
		track_common(d, t);
		gs_effect_set_texture(d->p[P_ref_lo], d->ref_gn[0]);
	});
}

void track_pick(Cover *d, const Track &t)
{
	pass(d, d->pose_tmp[0], 4, 1, "Pick", [&] {
		track_common(d, t);
		set_tex(d->p[P_rot_tex], d->rot_tr);
	});
}

// Gauss-Newton step `it` (0: from Pick's pose into pose_tmp[1]; 1: from there into the new pose),
// one level at a time: 0 terms, 1 sums, 2 solve.
void track_gn(Cover *d, const Track &t, int it, int level)
{
	gs_texrender_t *in = d->pose_tmp[it];
	bool final = it == 1;
	if (level == 0)
		pass(d, d->gn_terms, GNT_W, GNT_H, "GNTerms", [&] {
			set_tex(d->p[P_pose_tex], in);
			gs_effect_set_texture(d->p[P_ref_gn], d->ref_gn[it + 1]);
			gs_effect_set_texture(d->p[P_ref_lo], d->ref_gn[0]);
			gs_effect_set_texture(d->p[P_ref_lum], d->ref_lum);
			gs_effect_set_float(d->p[P_gn_photo], it == 0 ? -16.0f : 16.0f);
			gs_effect_set_float(d->p[P_ref_n], (float)maps::REF_N);
		});
	else if (level == 1)
		pass(d, d->gn_red, GNT_W / 8, GNT_H / 8, "GNSum", [&] { set_tex(d->p[P_gn_terms], d->gn_terms); });
	else
		pass(d, final ? d->pose[1 - d->pcur] : d->pose_tmp[1], 4, 1, "GNSolve", [&] {
			track_common(d, t);
			set_tex(d->p[P_state_tex], d->state[d->cur]);
			set_tex(d->p[P_gn_red], d->gn_red);
			set_tex(d->p[P_pose_tex], in);
			gs_effect_set_float(d->p[P_gn_final], final ? 1.0f : 0.0f);
		});
}

// What drawing the clean map needs (Fore, Grow, Clean, Combined).
void set_track_draw(Cover *d)
{
	gs_effect_set_texture(d->p[P_pose_tex], d->tracking ? gs_texrender_get_texture(d->pose[d->pcur]) : nullptr);
	gs_effect_set_texture(d->p[P_ref_col], d->ref_col);
	gs_effect_set_texture(d->p[P_fill_tex], d->filled ? gs_texrender_get_texture(d->fill_tr) : nullptr);
	gs_effect_set_texture(d->p[P_grow_tex], d->tracking ? gs_texrender_get_texture(d->grow_tr) : nullptr);
	set_vec2(d->p[P_fore_size], d->rw / d->fore_cell, d->rh / d->fore_cell);
	gs_effect_set_float(d->p[P_fore_cell], (float)d->fore_cell);
	// how far an icon (a teammate's portrait, a marker) reaches past what Fore finds of it
	gs_effect_set_float(d->p[P_reach], (float)(13.0 * d->cR / DEF_R + 3.0 * d->ck));
	gs_effect_set_float(d->p[P_ref_n], (float)maps::REF_N);
}

// Icons on the map (Fore), grown by an icon's reach (Grow): past the map's edge the game behind them
// is filled in. With the first Gauss-Newton step's pose (within a pixel or so of the last; the
// blocks are 8 px), so they run alongside the second step.
void track_fore(Cover *d)
{
	d->fore_cell = d->ck > 1.5 ? 16 : 8; // rw and rh are multiples of 16
	pass(d, d->fore_tr, d->rw / d->fore_cell, d->rh / d->fore_cell, "Fore", [&] {
		set_track_draw(d);
		set_tex(d->p[P_pose_tex], d->pose_tmp[1]);
	});
}

void track_grow(Cover *d)
{
	pass(d, d->grow_tr, d->rw / d->fore_cell, d->rh / d->fore_cell, "Grow", [&] {
		set_track_draw(d);
		gs_effect_set_texture(d->p[P_grow_tex], nullptr); // it's the target
		set_tex(d->p[P_fore_tex], d->fore_tr);
		if (d->own_ran)
			set_tex(d->p[P_own_tex], d->own_tr);
		else
			gs_effect_set_texture(d->p[P_own_tex], nullptr);
	});
}

// Your own icon (Show yourself), on Fore's grid: from the copy and last frame's Grow, so it runs in the
// first level, alongside the tracking; Grow passes its center on.
void track_own(Cover *d)
{
	d->fore_cell = d->ck > 1.5 ? 16 : 8;
	d->own_ran = pass(d, d->own_tr, d->rw / d->fore_cell, d->rh / d->fore_cell, "Own", [&] {
		set_vec2(d->p[P_fore_size], d->rw / d->fore_cell, d->rh / d->fore_cell);
		gs_effect_set_float(d->p[P_fore_cell], (float)d->fore_cell);
		// last frame's Grow: where the icon was (Grow runs after this)
		set_tex(d->p[P_grow_tex], d->grow_tr);
	});
}

// The pose read back (a few frames late, with the Fit pass): when the tracker was last locked, and
// Valorant's minimap zoom learned once it has been locked and matching well for 3 s.
void tracking_readback(Cover *d)
{
	double now = now_sec();
	float lock = d->rb_pose[2][0], q = d->rb_pose[1][3];
	obs_log(LOG_DEBUG, "track: lock %.2f lost %.2fs match %.3f | turn %.2f scale %.4f at %.1f, %.1f | raw %.3f %.0f %.0f",
		lock, d->rb_pose[2][1], q, d->rb_pose[0][0] * 57.29578, std::exp(d->rb_pose[0][1]), d->rb_pose[0][2],
		d->rb_pose[0][3], d->rb_pose[2][3], 0.0, 0.0);
	if (lock >= 0.5f) {
		d->locked_at = now;
		d->acq_tries = 0;
	}
	if (!(d->tracking && lock >= 1.0f && q >= Q_GOOD + 0.1)) {
		d->steady_since = -1;
		return;
	}
	if (d->steady_since < 0)
		d->steady_since = now;
	if (now - d->steady_since >= 3.0 && d->cR > 0) {
		double sc = std::exp((double)d->rb_pose[0][1]) / d->cR;
		if (sc > 0.0005 && sc < 0.01 && std::abs(sc / d->map_scale - 1) > 0.01) {
			d->map_scale = sc;
			d->save_scale = true;
			obs_log(LOG_INFO, "minimap zoom learned: %.7f", sc);
		}
		d->steady_since = now;
	}
}

// The CPU search: when the tracker hasn't been locked for a second while the minimap is on screen, the
// Feat pass (64x64) is read back two frames later and searched on a thread; at most once a second.
// The first two tries look only at the map in use, then at every map. Each search covers 0.72-1.36x
// of the expected scale; from the second try at every map on, every other try moves it to 1.45x, 0.69x,
// 2.1x or 0.48x of the learned zoom, so a zoom far from it (a fresh install, a changed setting) is
// found within several seconds and then learned, and a try that failed on a bad frame (a flash, a
// fade) is soon repeated at the learned zoom. A search over every map costs about a quarter of a
// second of one core; once every zoom has been tried at every map (10 tries) and it is still lost (a
// map not in the catalog yet, another game's round minimap), the tries slow down to one every 2 s,
// and after two more rounds of zooms to one every 5 s, so it never keeps a core busy. Finding the
// map, or the tracker finding it by itself, starts over at once a second.
void acquisition(Cover *d)
{
	double now = now_sec();
	acquire::Result res;
	bool got = false, busy;
	{
		std::lock_guard<std::mutex> g(d->acq_job->mx);
		if (d->acq_job->ready) {
			d->acq_job->ready = false;
			res = d->acq_job->res;
			got = true;
		}
		busy = d->acq_job->busy;
	}
	if (got)
		obs_log(LOG_DEBUG, "map search: %s match %.3f, next best %.3f, turn %.1f, scale %.4f, at %.1f, %.1f",
			maps::name_of(res.uuid).c_str(), res.score, res.second, res.theta * 57.29578, std::exp(res.lns),
			res.ux, res.uy);
	// Lost: not locked for a second (a flash or the big map only drops it for a moment). A search's
	// result is used only if the tracker hasn't found the map again by itself meanwhile. One that
	// comes in while the ring is being re-confirmed after a small refit (rb_on -1) is held until
	// that's done (up to 2 s): it is still right, and searching again would only find it later.
	bool lost = d->rb_on == 1 && now - d->locked_at > 1.0 && now - d->reset_at > 1.0;
	if (got && res.ok && d->rb_on == -1) {
		d->acq_held = res;
		d->acq_held_at = now;
		got = false;
	} else if (!got && d->acq_held_at >= 0 && d->rb_on != -1) {
		if (lost && d->locked_at < d->acq_held_at && now - d->acq_held_at < 2.0) {
			res = d->acq_held;
			got = true;
		}
		d->acq_held_at = -1;
	}
	if (got && res.ok && lost) {
		d->override_uuid = res.uuid == d->seen_uuid ? "" : res.uuid;
		d->seed[0] = (float)res.theta, d->seed[1] = (float)res.lns;
		d->seed[2] = (float)res.ux, d->seed[3] = (float)res.uy;
		d->seed_uuid = res.uuid;
		d->seed_next = true;
		obs_log(LOG_INFO, "map found by looking: %s (match %.2f, next best %.2f)", maps::name_of(res.uuid).c_str(),
			res.score, res.second);
	}
	if (d->feat_staged) {
		if (d->frame - d->feat_frame < 2)
			return;
		d->feat_staged = false;
		acquire::Request req;
		req.radius = d->cR;
		static const double WIDEN[] = {1.0, 1.45, 1.0, 1 / 1.45, 1.0, 2.1, 1.0, 1 / 2.1};
		int wide = d->ref_shape ? d->acq_tries - 2 : d->acq_tries; // tries at every map so far
		req.scale = d->map_scale * (wide <= 0 ? 1.0 : WIDEN[wide % 8]);
		if (d->ref_shape && d->acq_tries < 2)
			req.maps.push_back(d->ref_shape);
		else
			req.maps = maps::shapes();
		uint8_t *base = nullptr;
		uint32_t pitch = 0;
		if (req.maps.empty() || !gs_stagesurface_map(d->feat_stage, &base, &pitch)) {
			d->next_acq = now + 0.5;
			return;
		}
		const int N = acquire::FEAT_N;
		req.m.resize((size_t)N * N);
		req.w.resize((size_t)N * N);
		for (int y = 0; y < N; y++)
			for (int x = 0; x < N; x++) {
				const uint8_t *px = base + (size_t)y * pitch + (size_t)x * 4;
				req.m[(size_t)y * N + x] = px[0] / 255.0f;
				req.w[(size_t)y * N + x] = px[1] / 255.0f;
			}
		gs_stagesurface_unmap(d->feat_stage);
		d->acq_tries++;
		d->next_acq = now + (d->acq_tries <= 10 ? 1.0 : d->acq_tries <= 26 ? 2.0 : 5.0);
		auto job = d->acq_job;
		{
			std::lock_guard<std::mutex> g(job->mx);
			job->busy = true;
		}
		decoders++;
		std::thread([job, req = std::move(req)] {
			if (const char *dir = getenv("MAPCOVER_DUMP_SEARCH")) // (tools/perf/bench)
				acquire::dump(dir, req);
			acquire::Result r = acquire::search(req, &stop_decoding);
			{
				std::lock_guard<std::mutex> g(job->mx);
				job->res = r;
				job->ready = true;
				job->busy = false;
			}
			decoders--;
		}).detach();
		return;
	}
	if (lost && !busy && now >= d->next_acq &&
	    pass(d, d->feat_tr, FEAT_N, FEAT_N, "Feat")) { // only now: the tracker doesn't use it
		gs_stage_texture(d->feat_stage, gs_texrender_get_texture(d->feat_tr));
		d->feat_staged = true;
		d->feat_frame = d->frame;
	}
}

// ------------------------------------------------------------------ the frame

// Detection, state and helper passes: once per frame, even if the source is drawn in several views.
void prepare(Cover *d, double dt)
{
	prof_frame(d);
	double k = d->ck, cx = d->ccx, cy = d->ccy, R = d->cR;
	Batch fit;
	bool do_fit = plan_fit(d, fit);
	double mg = std::max(56 * k, image_reach(d) - R + 4 * k);
	double rx = std::floor(cx - R - mg), ry = std::floor(cy - R - mg);
	double x1 = std::ceil(cx + R + mg), y1 = std::ceil(cy + R + mg);
	{
		// the preview's square too (take_snapshot moves it inside the frame)
		double sx, sy, side;
		snap_square(d, sx, sy, side);
		x1 = std::max(x1, std::ceil(sx + side)), y1 = std::max(y1, std::ceil(sy + side));
	}
	if (d->searching) {
		// Searching: the whole area any minimap size can cover.
		rx = std::min(rx, 0.0), ry = std::min(ry, 0.0);
		x1 = std::max(x1, std::ceil(SEARCH_W * k)), y1 = std::max(y1, std::ceil(SEARCH_H * k));
	}
	double rw = std::ceil((x1 - rx) / 16) * 16; // multiples of 16 so the smaller copies line up
	double rh = std::ceil((y1 - ry) / 16) * 16;

	if (!copy_region(d, rx, ry, rw, rh))
		return;
	d->rx = rx, d->ry = ry, d->rw = rw, d->rh = rh;
	d->have_region = true;
	if (d->sw != d->last_sw || d->sh != d->last_sh) {
		d->reset_next = true;
		d->last_sw = d->sw, d->last_sh = d->sh;
	}

	// In levels (see the effect's "Speed"): each level reads only what earlier ones made.
	bool track = track_wanted(d);
	bool blend_fill = d->s_blend > 0 || track;
	// While the clean map is locked and nothing blends, the fill is only its fallback (it shows as
	// the lock fades): every 4th frame is enough.
	bool fill_fallback = d->s_blend <= 0 && d->tracking && d->rb_pose_ok && d->rb_pose[2][0] >= 1.0f;
	bool fill_now = blend_fill && (!d->filled || d->fill_w != rw || d->fill_h != rh || !fill_fallback ||
				       (d->frame & 3) == 0);
	d->tracking = false;
	d->cleaned = false;
	if (track)
		choose_map(d);
	else {
		d->reset_next = true; // on again: start from scratch
		d->feat_staged = false;
	}
	bool trk = track && d->ref_col;
	Track tk;

	// 1: from the copy alone
	pass(d, d->det_tr, 32, 4, "DetectPre");
	if (blend_fill)
		update_boundary(d, dt);
	if (trk) {
		tk = track_begin(d, dt);
		track_rot(d, tk);
	}
	d->own_ran = false;
	if (trk && d->show_self && d->s_mates > 0)
		track_own(d);
	// 2
	update_state(d, dt);
	if (fill_now) {
		d->filled = pass(d, d->fill_tr, rw / 8, rh / 8, "Fill", [&] { set_tex(d->p[P_bnd], d->bnd[d->bcur]); });
		d->fill_w = rw, d->fill_h = rh;
	} else if (!blend_fill) {
		d->filled = false;
	}
	if (trk) {
		d->tracking = true;
		track_pick(d, tk);
		// 3-5: the first Gauss-Newton step; 6-8: the second, with Fore and Grow
		for (int level = 0; level < 3; level++)
			track_gn(d, tk, 0, level);
		track_gn(d, tk, 1, 0);
		track_fore(d);
		track_gn(d, tk, 1, 1);
		track_grow(d);
		track_gn(d, tk, 1, 2);
		d->pcur = 1 - d->pcur;
	}
	if (track)
		acquisition(d);

	// The blur (sigma ~0.7x the slider) is made at the size where it spans 1-2 texels: the cleaned
	// map is halved down to there (one tap per texel), blurred across and down with 9 taps, and
	// Combined reads it with one bilinear tap. Below ~1.4 px it is a small tent instead.
	d->blur_mode = 0;
	d->blur_tex = nullptr;
	if (d->s_blend > 0 && d->s_blend < 1 && d->blur > 0) {
		if (track)
			d->cleaned = pass(d, d->clean, rw, rh, "Clean", [&] {
				set_track_draw(d);
				// whether the minimap's ring is seen (the fill steps aside while it's not)
				set_tex(d->p[P_state_tex], d->state[d->cur]);
			});
		double sig = 0.7 * d->blur * k;
		d->blur_mode = sig < 1 ? 1 : 2;
		if (d->blur_mode == 2) {
			gs_texture_t *src = clean_tex(d);
			double w = rw, h = rh, t = 1;
			int lvl = 0;
			while (t * 2 <= sig && lvl < 3) {
				lvl++, t *= 2, w /= 2, h /= 2;
				gs_texture_t *from = src;
				pass(d, d->btex[lvl - 1], w, h, "Half",
				     [&] { gs_effect_set_texture(d->p[P_blur_small], from); });
				src = gs_texrender_get_texture(d->btex[lvl - 1]);
			}
			for (int axis = 0; axis < 2; axis++) {
				gs_texture_t *from = src;
				pass(d, d->btex[3 + axis], w, h, "Gauss", [&] {
					gs_effect_set_texture(d->p[P_blur_small], from);
					if (axis == 0)
						set_vec2(d->p[P_blur_dir], 1 / w, 0);
					else
						set_vec2(d->p[P_blur_dir], 0, 1 / h);
					gs_effect_set_float(d->p[P_blur_sig], (float)(sig / t));
				});
				src = gs_texrender_get_texture(d->btex[3 + axis]);
			}
			d->blur_tex = src;
		}
	}
	if (do_fit)
		fit_pass(d, fit);
}

void publish_status(Cover *d)
{
	std::lock_guard<std::mutex> g(d->status_mx);
	CoverStatus &s = d->status;
	s.seen = d->rb_on;
	s.absent_s = d->rb_absent;
	s.fit = d->rb_fit;
	s.searching = d->searching;
	s.cx = d->cx, s.cy = d->cy, s.radius = d->radius;
	s.width = (int)d->sw, s.height = (int)d->sh;
	s.map = d->tracking ? d->ref_name : "";
	s.map_by_log = d->tracking && d->override_uuid.empty() && d->ref_uuid == d->seen_uuid;
	s.track = !d->tracking ? -1 : (d->rb_pose_ok && d->rb_pose[2][0] >= 0.5f) ? 1 : 0;
	s.match = d->tracking && d->rb_pose_ok ? std::clamp((double)d->rb_pose[1][3], 0.0, 1.0) : -1.0;
	d->status_ns = os_gettime_ns();
}

// The Combined pass's parameters, for the box (bx0, by0) .. (bx1, by1).
void set_combined(Cover *d, double bx0, double by0, double bx1, double by1, bool out_linear)
{
	set_common(d);
	set_tex(d->p[P_state_tex], d->state[d->cur]);
	set_track_draw(d);
	gs_effect_set_texture(d->p[P_clean], clean_tex(d));
	gs_effect_set_texture(d->p[P_blur_small], d->blur_tex ? d->blur_tex : clean_tex(d));
	gs_effect_set_bool(d->p[P_have_clean], d->cleaned);
	gs_effect_set_float(d->p[P_blur_mode], (float)d->blur_mode);
	set_vec2(d->p[P_box_origin], bx0, by0);
	set_vec2(d->p[P_box_size], bx1 - bx0, by1 - by0);
	gs_effect_set_float(d->p[P_t], (float)d->t);
	gs_effect_set_float(d->p[P_s_blend], (float)d->s_blend);
	gs_effect_set_float(d->p[P_blur_px], (float)((d->blur_mode == 2 ? 1.7 : 1.0) * d->blur * d->ck));
	gs_effect_set_float(d->p[P_detail], (float)d->detail);
	gs_effect_set_bool(d->p[P_debug], d->debug);
	gs_effect_set_texture(d->p[P_overlay], d->img_tex);
	gs_effect_set_float(d->p[P_s_img], image_on(d) ? (float)d->s_img : 0.0f);
	set_vec2(d->p[P_img_size], d->pic ? d->pic->w : 1, d->pic ? d->pic->h : 1);
	gs_effect_set_float(d->p[P_img_scale], (float)d->img_scale);
	gs_effect_set_bool(d->p[P_img_round], d->img_round);
	gs_effect_set_bool(d->p[P_out_linear], out_linear);
}

void draw_combined(Cover *d, double bx0, double by0, double bx1, double by1)
{
	gs_timer_t *pt = prof_start(d, "Combined");
	gs_blend_state_push();
	gs_enable_blending(true);
	gs_blend_function_separate(GS_BLEND_SRCALPHA, GS_BLEND_INVSRCALPHA, GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
	gs_matrix_push();
	gs_matrix_translate3f((float)bx0, (float)by0, 0.0f);
	while (gs_effect_loop(d->effect, "Combined"))
		gs_draw_sprite(nullptr, 0, (uint32_t)(bx1 - bx0), (uint32_t)(by1 - by0));
	gs_matrix_pop();
	gs_blend_state_pop();
	prof_stop(pt);
}

// The preview: the region (the game) drawn twice into a 2*SNAP x SNAP picture of the disc's box,
// the second time with the cover on top, then copied to the CPU a frame later (no stall).
void take_snapshot(Cover *d)
{
	double bx0, by0, bx1, by1;
	cover_box(d, bx0, by0, bx1, by1);
	double px0, py0, side;
	snap_square(d, px0, py0, side);
	gs_texrender_reset(d->snap_tr);
	if (!gs_texrender_begin(d->snap_tr, 2 * SNAP, SNAP))
		return;
	bool lin = gs_get_linear_srgb();
	bool fb = gs_framebuffer_srgb_enabled();
	gs_set_linear_srgb(false);
	gs_enable_framebuffer_srgb(false);
	vec4 clear;
	vec4_zero(&clear);
	gs_clear(GS_CLEAR_COLOR, &clear, 0.0f, 0);
	gs_effect_t *def = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	gs_texture_t *reg = gs_texrender_get_texture(d->region);
	bool layers = any_layer(d);
	for (int half = 0; half < 2; half++) {
		gs_set_viewport(half * SNAP, 0, SNAP, SNAP);
		gs_ortho((float)px0, (float)(px0 + side), (float)py0, (float)(py0 + side), -100.0f, 100.0f);
		gs_blend_state_push();
		gs_enable_blending(false);
		gs_effect_set_texture(gs_effect_get_param_by_name(def, "image"), reg);
		gs_matrix_push();
		gs_matrix_translate3f((float)d->rx, (float)d->ry, 0.0f);
		while (gs_effect_loop(def, "Draw"))
			gs_draw_sprite(reg, 0, (uint32_t)d->rw, (uint32_t)d->rh);
		gs_matrix_pop();
		gs_blend_state_pop();
		if (half == 1 && layers) {
			set_combined(d, bx0, by0, bx1, by1, false);
			draw_combined(d, bx0, by0, bx1, by1);
		}
	}
	gs_set_linear_srgb(lin);
	gs_enable_framebuffer_srgb(fb);
	gs_texrender_end(d->snap_tr);
	gs_stage_texture(d->snap_stage, gs_texrender_get_texture(d->snap_tr));
	d->snap_staged = true;
	d->snap_frame = d->frame;
}

void read_snapshot(Cover *d)
{
	uint8_t *base = nullptr;
	uint32_t pitch = 0;
	d->snap_staged = false;
	if (!gs_stagesurface_map(d->snap_stage, &base, &pitch))
		return;
	{
		std::lock_guard<std::mutex> g(d->status_mx);
		d->snap_buf.resize((size_t)2 * SNAP * SNAP * 4);
		for (int y = 0; y < SNAP; y++)
			memcpy(d->snap_buf.data() + (size_t)y * 2 * SNAP * 4, base + (size_t)y * pitch,
			       (size_t)2 * SNAP * 4);
		d->snap_seq++;
	}
	gs_stagesurface_unmap(d->snap_stage);
	d->snap_cv.notify_all();
}

// ------------------------------------------------------------------ obs_source_info

void cover_defaults(obs_data_t *s)
{
	obs_data_set_default_int(s, "blend", 12);
	obs_data_set_default_int(s, "mates", 100);
	obs_data_set_default_double(s, "map_scale", DEF_SCALE);
	obs_data_set_default_int(s, "img", 0);
	obs_data_set_default_string(s, "image", "");
	obs_data_set_default_double(s, "img_scale", 1.0);
	obs_data_set_default_bool(s, "img_round", true);
	obs_data_set_default_bool(s, "show_self", true);
	obs_data_set_default_double(s, "blur", 1.0);
	obs_data_set_default_double(s, "smooth", 0.15);
	obs_data_set_default_double(s, "detail", 0.0);
	obs_data_set_default_double(s, "hold", 1.5);
	obs_data_set_default_double(s, "cx", 227.5);
	obs_data_set_default_double(s, "cy", 251.0);
	obs_data_set_default_double(s, "radius", DEF_R);
	obs_data_set_default_bool(s, "auto", true);
	obs_data_set_default_bool(s, "debug", false);
}

void cover_update(void *data, obs_data_t *s)
{
	Cover *d = static_cast<Cover *>(data);
	d->s_blend = obs_data_get_int(s, "blend") / 100.0;
	d->s_mates = obs_data_get_int(s, "mates") / 100.0;
	double ms = obs_data_get_double(s, "map_scale");
	d->map_scale = ms > 0.0005 && ms < 0.01 ? ms : DEF_SCALE;
	d->blur = obs_data_get_double(s, "blur");
	d->smooth = obs_data_get_double(s, "smooth");
	d->detail = obs_data_get_double(s, "detail");
	d->hold = obs_data_get_double(s, "hold");
	d->cx = obs_data_get_double(s, "cx");
	d->cy = obs_data_get_double(s, "cy");
	d->radius = obs_data_get_double(s, "radius");
	d->debug = obs_data_get_bool(s, "debug");
	d->show_self = obs_data_get_bool(s, "show_self");
	d->auto_fit = obs_data_get_bool(s, "auto");
	d->img_scale = std::clamp(obs_data_get_double(s, "img_scale"), 0.5, 1.5);
	d->img_round = obs_data_get_bool(s, "img_round");
	std::string path = obs_data_get_string(s, "image");
	if (path != d->img_path) {
		d->img_path = path;
		request_image(d, path);
	}
	d->s_img = obs_data_get_int(s, "img") / 100.0;
}

void *cover_create(obs_data_t *settings, obs_source_t *source)
{
	Cover *d = new Cover();
	d->source = source;
	d->img_job = std::make_shared<ImgJob>();
	d->acq_job = std::make_shared<AcqJob>();
	cover_update(d, settings);
	make_gfx(d);
	return d;
}

void cover_destroy(void *data)
{
	Cover *d = static_cast<Cover *>(data);
	free_gfx(d);
	delete d;
}

uint32_t cover_width(void *data)
{
	uint32_t w, h;
	target_size(static_cast<Cover *>(data), w, h);
	return w;
}

uint32_t cover_height(void *data)
{
	uint32_t w, h;
	target_size(static_cast<Cover *>(data), w, h);
	return h;
}

void cover_tick(void *data, float seconds)
{
	Cover *d = static_cast<Cover *>(data);
	d->t += seconds;
	if (d->t > 3600)
		d->t -= 3600;
	tick_image(d, seconds);
	d->pending += seconds;
	// Keep a found minimap in the settings, so it is right straight away next time.
	if (d->save_geo.exchange(false)) {
		obs_data_t *s = obs_source_get_settings(d->source);
		obs_data_set_double(s, "cx", d->cx);
		obs_data_set_double(s, "cy", d->cy);
		obs_data_set_double(s, "radius", d->radius);
		obs_data_release(s);
	}
	// ... and Valorant's minimap zoom
	if (d->save_scale.exchange(false)) {
		obs_data_t *s = obs_source_get_settings(d->source);
		obs_data_set_double(s, "map_scale", d->map_scale);
		obs_data_release(s);
	}
}

void cover_render(void *data, gs_effect_t *)
{
	Cover *d = static_cast<Cover *>(data);
	uint32_t w, h;
	target_size(d, w, h);
	if (!d->effect || w == 0 || h == 0) {
		skip(d);
		return;
	}
	double k = h / 1080.0;
	double cx = d->cx * k, cy = d->cy * k, R = d->radius * k;
	d->ccx = cx, d->ccy = cy, d->cR = R, d->ck = k, d->sw = w, d->sh = h;

	if (d->pending > 0) {
		double dt = std::min(d->pending, 0.1);
		d->pending = 0;
		prepare(d, dt);
		publish_status(d);
	}

	// The settings page's preview: last frame's picture to the CPU, and a new one if it's waiting.
	if (d->snap_staged && d->frame > d->snap_frame)
		read_snapshot(d);
	if (!d->snap_staged && d->have_region && d->snap_want.exchange(false))
		take_snapshot(d);

	// The frame itself, straight to the output.
	skip(d);
	if (!d->have_region || !any_layer(d))
		return;

	// The layers, only inside the cover's bounding box.
	double bx0, by0, bx1, by1;
	cover_box(d, bx0, by0, bx1, by1);
	set_combined(d, bx0, by0, bx1, by1, gs_framebuffer_srgb_enabled());
	draw_combined(d, bx0, by0, bx1, by1);
}

std::function<void()> g_open_settings;

void percent_list(obs_properties_t *p, const char *key, const char *label)
{
	// any whole percent (0 = off)
	obs_property_t *l = obs_properties_add_int_slider(p, key, label, 0, 100, 1);
	obs_property_int_set_suffix(l, "%");
}

// OBS's own properties window: everything is here too, but the settings page is the nicer way.
obs_properties_t *cover_properties(void *)
{
	obs_properties_t *p = obs_properties_create();
	if (g_open_settings)
		obs_properties_add_button(p, "open_settings", "Open the settings page (presets, live status, update)",
					  [](obs_properties_t *, obs_property_t *, void *) {
						  if (g_open_settings)
							  g_open_settings();
						  return false;
					  });
	percent_list(p, "mates", "Clean map (no teammates, no vision cones)");
	obs_properties_add_bool(p, "show_self", "   Clean map: show yourself (your own icon shows through)");
	percent_list(p, "blend", "Blend into the game (100% = map fully hidden)");
	obs_properties_add_float_slider(p, "blur", "   Blend: blur what shows through (px, 0 = sharp)", 0, 16, 1);
	obs_properties_add_float_slider(p, "smooth", "   Blend: smoothing (s, higher = calmer while moving)", 0, 1,
					0.01);
	obs_properties_add_float_slider(p, "detail", "   Blend: mirrored edge texture (0 = off)", 0, 1, 0.01);
	percent_list(p, "img", "Your image over the minimap");
	obs_properties_add_path(p, "image", "   Image: the picture or GIF", OBS_PATH_FILE,
				"Images (*.png *.jpg *.jpeg *.gif *.webp *.bmp);;All files (*.*)", nullptr);
	obs_properties_add_float_slider(p, "img_scale", "   Image: size (1 = exactly the minimap)", 0.5, 1.5, 0.01);
	obs_properties_add_bool(p, "img_round",
				"   Image: cut to the minimap's circle (off: the whole image, fitted inside)");
	obs_properties_add_float_slider(p, "hold", "Keep going after the minimap disappears (s)", 0, 5, 0.05);
	obs_properties_add_bool(
		p, "auto", "Find the minimap automatically (follows Valorant's minimap size; fills in the ring below)");
	obs_properties_add_float(p, "cx", "Ring center X (px at 1080p)", 0, 1920, 0.5);
	obs_properties_add_float(p, "cy", "Ring center Y (px at 1080p)", 0, 1080, 0.5);
	obs_properties_add_float(p, "radius", "Ring radius (px at 1080p)", 50, 540, 0.5);
	obs_properties_add_bool(
		p, "debug",
		"Show probes (cyan ring = where it looks; green/yellow/red = ring found; magenta = the map's edges as "
		"placed; purple = icons found)");
	return p;
}

} // namespace

void stop_covers()
{
	// A big GIF can take a few seconds: decoding stops between frames when asked (a map search too).
	stop_decoding = true;
	for (int i = 0; i < 100 && decoders > 0; i++)
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	if (decoders > 0)
		obs_log(LOG_WARNING, "an image or a map search is still running while unloading");
}

void set_open_settings(std::function<void()> fn)
{
	g_open_settings = std::move(fn);
}

const char *filter_id()
{
	return ID;
}

void register_cover()
{
	obs_source_info info = {};
	info.id = ID;
	info.type = OBS_SOURCE_TYPE_FILTER;
	info.output_flags = OBS_SOURCE_VIDEO;
	info.get_name = [](void *) {
		return NAME;
	};
	info.create = cover_create;
	info.destroy = cover_destroy;
	info.update = cover_update;
	info.get_defaults = cover_defaults;
	info.get_properties = cover_properties;
	info.get_width = cover_width;
	info.get_height = cover_height;
	info.video_tick = cover_tick;
	info.video_render = cover_render;
	obs_register_source(&info);
}

std::vector<obs_source_t *> all_covers()
{
	std::vector<obs_source_t *> found;
	obs_enum_all_sources(
		[](void *p, obs_source_t *src) {
			obs_source_enum_filters(
				src,
				[](obs_source_t *, obs_source_t *f, void *p2) {
					const char *id = obs_source_get_unversioned_id(f);
					if (id && strcmp(id, ID) == 0)
						static_cast<std::vector<obs_source_t *> *>(p2)->push_back(
							obs_source_get_ref(f));
				},
				p);
			return true;
		},
		&found);
	return found;
}

CoverStatus cover_status(obs_source_t *filter)
{
	CoverStatus s;
	if (!filter)
		return s;
	Cover *d = static_cast<Cover *>(obs_obj_get_data(filter));
	uint64_t at = 0;
	if (d && strcmp(obs_source_get_unversioned_id(filter), ID) == 0) {
		std::lock_guard<std::mutex> g(d->status_mx);
		s = d->status;
		at = d->status_ns;
	}
	s.name = obs_source_get_name(filter);
	obs_source_t *parent = obs_filter_get_parent(filter);
	s.parent = parent ? obs_source_get_name(parent) : "";
	s.enabled = obs_source_enabled(filter);
	s.showing = parent && obs_source_showing(parent);
	s.active = parent && obs_source_active(parent);
	s.age_s = at ? (double)(os_gettime_ns() - at) / 1e9 : 1e9;
	return s;
}

bool cover_snapshot(obs_source_t *filter, std::vector<uint8_t> &rgba, int wait_ms)
{
	if (!filter || strcmp(obs_source_get_unversioned_id(filter), ID) != 0)
		return false;
	Cover *d = static_cast<Cover *>(obs_obj_get_data(filter));
	if (!d)
		return false;
	std::unique_lock<std::mutex> lk(d->status_mx);
	uint64_t was = d->snap_seq;
	d->snap_want = true;
	if (!d->snap_cv.wait_for(lk, std::chrono::milliseconds(wait_ms), [&] { return d->snap_seq != was; }))
		return false;
	rgba = d->snap_buf;
	return true;
}

bool toggle_covers()
{
	auto list = all_covers();
	bool any_on = false;
	for (auto f : list)
		any_on = any_on || obs_source_enabled(f);
	for (auto f : list) {
		obs_source_set_enabled(f, !any_on);
		obs_source_release(f);
	}
	obs_log(LOG_INFO, "cover %s", any_on ? "off" : "on");
	return !any_on;
}

} // namespace mapcover
