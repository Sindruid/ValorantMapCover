// The Valorant Map Cover filter: the CPU side of data/minimap-cover.effect (which explains each
// pass), finding the minimap, your image, and the settings page's preview.
//
// Four layers, each with its own strength (0-100% in 10% steps), mixed together: hide vision cones,
// hide teammates, blend into the game, and your own image (a picture or animated GIF placed exactly
// over the minimap). Everything runs on the GPU and nothing stalls.
// Each frame:
//   1. the ~530x530 px around the minimap is copied into a small texture (the frame itself is drawn
//      straight to the output, never copied in full);
//   2. one pixel probes the minimap's thin light ring and folds the result into the previous state
//      (two 1x1 float textures, ping-pong): that is how the filter knows the minimap is on screen,
//      holds through flashes and menus, and animates in and out;
//   3. only if a layer needs them: the colors around the minimap (blend); a 1/8-size copy that finds
//      teammates, whose mask is held over time; cones and teammates removed at full size, steadied
//      where the minimap stands still; and the blurred shine-through, made from that cleaned map;
//   4. the layers are drawn only inside the cover's bounding box.
//
// Finding the minimap at any size (Valorant's "Minimap Size"): every 15 frames a tiny pass is read
// back to the CPU a few frames late (no stall). Only when not confident (no minimap for a second, or
// a poor fit) does it score batches of other ring sizes and positions; a ring found twice in a row
// is taken and saved into the ring settings.
#include "cover.hpp"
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

constexpr int NB = 48; // boundary points (must match the effect)
constexpr int ATLAS_SZ = 768;
constexpr int FEAT_SZ = 128;
constexpr int ATLAS_FEAT_SZ = 256;
constexpr int OWN_CAND_SZ = 64;
constexpr int OWN_CELLS_SZ = 16;
constexpr int COARSE_N = 72;
constexpr int GN_W = 48, GN_H = 16;
constexpr int PYR_LVLS = 7; // levels 0..6 (1/1 down to 1/64)
constexpr float ATLAS_SPAN = 2.60f;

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
	P_image, P_state_tex, P_bnd, P_bnd_prev, P_small, P_clean, P_blur_small, P_mask_prev, P_mask_tex,
	P_cand_tex, P_cells_tex, P_hist_prev, P_overlay,
	P_own_prev, P_own_tex, P_own_cand, P_own_cells,
	P_feat_cur, P_atlas_feat, P_atlas_col, P_atlas_meta,
	P_pose_prev, P_pose_tex, P_pose_coarse, P_gn_red, P_cone_tex,
	P_pyr_map, P_pyr_map_up, P_pyr_bg_up,
	P_reg_origin, P_reg_size, P_src_size, P_centre, P_radius, P_k, P_keep_own,
	P_fit_mode, P_fit_r0, P_fit_t0,
	P_dt, P_hold, P_bnd_alpha, P_box_origin, P_box_size, P_t,
	P_s_blend, P_s_mates, P_s_cones, P_blur_mode, P_blur_px, P_blur_dir, P_blur_sig, P_detail, P_debug,
	P_s_img, P_img_size, P_img_scale, P_img_round,
	P_out_linear, P_mask_valid, P_mask_origin, P_mask_size,
	P_gn_step, P_atlas_span, P_atlas_reset, P_pyr_texel,
	P_COUNT
};
const char *PARAM_NAMES[P_COUNT] = {
	"image", "state_tex", "bnd", "bnd_prev", "small", "clean", "blur_small", "mask_prev", "mask_tex",
	"cand_tex", "cells_tex", "hist_prev", "overlay",
	"own_prev", "own_tex", "own_cand", "own_cells",
	"feat_cur", "atlas_feat", "atlas_col", "atlas_meta",
	"pose_prev", "pose_tex", "pose_coarse", "gn_red", "cone_tex",
	"pyr_map", "pyr_map_up", "pyr_bg_up",
	"reg_origin", "reg_size", "src_size", "centre", "radius", "k", "keep_own",
	"fit_mode", "fit_r0", "fit_t0",
	"dt", "hold", "bnd_alpha", "box_origin", "box_size", "t",
	"s_blend", "s_mates", "s_cones", "blur_mode", "blur_px", "blur_dir", "blur_sig", "detail", "debug",
	"s_img", "img_size", "img_scale", "img_round",
	"out_linear", "mask_valid", "mask_origin", "mask_size",
	"gn_step", "atlas_span", "atlas_reset", "pyr_texel",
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

// Decoders still running (they run plugin code, so unloading waits for them) and the request to stop.
std::atomic<int> decoders{0};
std::atomic<bool> stop_decoding{false};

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
	double s_blend = 1, s_mates = 0, s_cones = 0, s_img = 0;
	bool keep_own = false;
	double blur = 12, smooth = 0.15, detail = 0, hold = 1.5;
	double img_scale = 1;
	bool img_round = true;
	double cx = 227.5, cy = 251.0, radius = DEF_R;
	bool debug = false, auto_fit = true;

	double t = 0, pending = 0;
	std::atomic<bool> save_geo{false};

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
	gs_texrender_t *region = nullptr, *small = nullptr, *clean = nullptr, *paint = nullptr, *smooth_tr = nullptr,
		       *cand_tr = nullptr, *cells_tr = nullptr, *fit_tr = nullptr, *cone_tr = nullptr;
	gs_texrender_t *own_cand = nullptr, *own_cells = nullptr, *feat_cur = nullptr, *atlas_feat = nullptr,
		       *pose_coarse = nullptr, *gn_red = nullptr;
	gs_texrender_t *btex[5] = {};
	gs_texrender_t *state[2] = {}, *bnd[2] = {}, *mask[2] = {}, *steady[2] = {};
	gs_texrender_t *own[2] = {}, *pose[2] = {}, *pose_tmp[2] = {}, *atlas_col[2] = {}, *atlas_meta[2] = {};
	gs_texrender_t *pyr_m[PYR_LVLS] = {}, *pyr_b[PYR_LVLS] = {};
	gs_texrender_t *pyr_mu[PYR_LVLS - 1] = {}, *pyr_bu[PYR_LVLS - 1] = {};
	gs_stagesurf_t *stage[3] = {};
	int cur = 0, bcur = 0, mcur = 0, scur = 0, ocur = 0, pcur = 0, acur = 0;
	bool v2_init = false, atlas_reset = true;
	double last_ccx = 0, last_ccy = 0, last_cR = 0;
	uint32_t last_sw = 0, last_sh = 0;

	// this frame
	double ccx = 0, ccy = 0, cR = 0, ck = 1;
	uint32_t sw = 0, sh = 0;
	bool have_region = false;
	double rx = 0, ry = 0, rw = 0, rh = 0;
	bool cleaned = false, painted = false, smoothed = false, steadied = false;
	bool mask_ok = false, have_mregion = false;
	double mrx = 0, mry = 0, mrw = 1, mrh = 1;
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
};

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
	d->small = tr(GS_RGBA);
	d->clean = tr(GS_RGBA);
	d->paint = tr(GS_RGBA);
	d->smooth_tr = tr(GS_RGBA);
	d->cand_tr = tr(GS_RGBA32F);  // icon center candidates (1/2 size)
	d->cells_tr = tr(GS_RGBA32F); // best icon center per 8x8 block
	d->fit_tr = tr(GS_RGBA32F);
	d->cone_tr = tr(GS_RGBA);
	d->own_cand = tr(GS_RGBA16F);
	d->own_cells = tr(GS_RGBA16F);
	d->feat_cur = tr(GS_RGBA16F);
	d->atlas_feat = tr(GS_RGBA16F);
	d->pose_coarse = tr(GS_RGBA32F);
	d->gn_red = tr(GS_RGBA32F);
	for (auto &b : d->btex) // 1/2, 1/4, 1/8 copies, then the two Gaussian passes
		b = tr(GS_RGBA);
	for (int i = 0; i < 2; i++) {
		d->state[i] = tr(GS_RGBA32F);
		d->bnd[i] = tr(GS_RGBA32F);
		d->mask[i] = tr(GS_RGBA);   // teammate mask held over time (ping-pong)
		d->steady[i] = tr(GS_RGBA); // the cleaned region, steadied (ping-pong)
		d->own[i] = tr(GS_RGBA32F);
		d->pose[i] = tr(GS_RGBA32F);
		d->pose_tmp[i] = tr(GS_RGBA32F);
		d->atlas_col[i] = tr(GS_RGBA16F);
		d->atlas_meta[i] = tr(GS_RGBA16F);
	}
	for (int l = 0; l < PYR_LVLS; l++) {
		d->pyr_m[l] = tr(GS_RGBA16F);
		d->pyr_b[l] = tr(GS_RGBA16F);
		if (l < PYR_LVLS - 1) {
			d->pyr_mu[l] = tr(GS_RGBA16F);
			d->pyr_bu[l] = tr(GS_RGBA16F);
		}
	}
	for (auto &s : d->stage)
		s = gs_stagesurface_create(FIT_W, FIT_H, GS_RGBA32F);
	d->snap_tr = tr(GS_RGBA);
	d->snap_stage = gs_stagesurface_create(2 * SNAP, SNAP, GS_RGBA);
	if (d->effect) {
		for (int i = 0; i < P_COUNT; i++)
			d->p[i] = gs_effect_get_param_by_name(d->effect, PARAM_NAMES[i]);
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
	gs_effect_destroy(d->effect);
	gs_texrender_t *list[] = {d->region,   d->small,      d->clean,      d->paint,     d->smooth_tr,
				  d->cand_tr,  d->cells_tr,   d->fit_tr,     d->cone_tr,   d->own_cand,
				  d->own_cells, d->feat_cur,  d->atlas_feat, d->pose_coarse, d->gn_red};
	for (auto t : list)
		gs_texrender_destroy(t);
	for (auto t : d->btex)
		gs_texrender_destroy(t);
	for (int i = 0; i < 2; i++) {
		gs_texrender_destroy(d->state[i]);
		gs_texrender_destroy(d->bnd[i]);
		gs_texrender_destroy(d->mask[i]);
		gs_texrender_destroy(d->steady[i]);
		gs_texrender_destroy(d->own[i]);
		gs_texrender_destroy(d->pose[i]);
		gs_texrender_destroy(d->pose_tmp[i]);
		gs_texrender_destroy(d->atlas_col[i]);
		gs_texrender_destroy(d->atlas_meta[i]);
	}
	for (int l = 0; l < PYR_LVLS; l++) {
		gs_texrender_destroy(d->pyr_m[l]);
		gs_texrender_destroy(d->pyr_b[l]);
		if (l < PYR_LVLS - 1) {
			gs_texrender_destroy(d->pyr_mu[l]);
			gs_texrender_destroy(d->pyr_bu[l]);
		}
	}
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
	return d->s_blend + d->s_mates + d->s_cones > 0 || image_on(d) || d->debug;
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
	gs_texrender_reset(d->region);
	if (!gs_texrender_begin(d->region, (uint32_t)rw, (uint32_t)rh))
		return false;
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
	gs_effect_set_bool(d->p[P_keep_own], d->keep_own);
	gs_effect_set_float(d->p[P_s_mates], (float)d->s_mates);
	gs_effect_set_float(d->p[P_s_cones], (float)d->s_cones);
	gs_effect_set_float(d->p[P_atlas_span], ATLAS_SPAN);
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
template<class F> bool pass(Cover *d, gs_texrender_t *tr, double w, double h, const char *tech, F &&extra)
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
bool pass(Cover *d, gs_texrender_t *tr, double w, double h, const char *tech)
{
	return pass(d, tr, w, h, tech, [] {});
}

void update_state(Cover *d, double dt)
{
	gs_texrender_t *prev = d->state[d->cur];
	if (pass(d, d->state[1 - d->cur], 1, 1, "Detect", [&] {
		    set_tex(d->p[P_state_tex], prev);
		    gs_effect_set_float(d->p[P_dt], (float)dt);
		    gs_effect_set_float(d->p[P_hold], (float)d->hold);
	    }))
		d->cur = 1 - d->cur;
}

// The teammate mask, held over time with motion compensation via the rigid map pose and gated by
// atlas map-proximity so cyan 3D background scenery outside the map is rejected.
bool update_mask(Cover *d, double dt)
{
	gs_texrender_t *prev = d->mask[d->mcur];
	bool valid = d->mask_ok && d->have_mregion;
	if (pass(d, d->mask[1 - d->mcur], d->rw, d->rh, "Mask", [&] {
		    set_tex(d->p[P_small], d->small);
		    set_tex(d->p[P_cells_tex], d->cells_tr);
		    set_tex(d->p[P_state_tex], d->state[d->cur]);
		    set_tex(d->p[P_own_tex], d->own[d->ocur]);
		    set_tex(d->p[P_pose_tex], d->pose[d->pcur]);
		    set_tex(d->p[P_atlas_meta], d->atlas_meta[d->acur]);
		    set_tex(d->p[P_mask_prev], prev);
		    set_vec2(d->p[P_mask_origin], d->mrx, d->mry);
		    set_vec2(d->p[P_mask_size], d->mrw, d->mrh);
		    gs_effect_set_float(d->p[P_mask_valid], valid ? 1.0f : 0.0f);
		    gs_effect_set_float(d->p[P_dt], (float)dt);
	    })) {
		d->mcur = 1 - d->mcur;
		d->mrx = d->rx, d->mry = d->ry, d->mrw = d->rw, d->mrh = d->rh;
		d->have_mregion = true;
		d->mask_ok = true;
		return true;
	}
	d->mask_ok = false;
	return false;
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
		d->atlas_reset = true;
		d->mask_ok = false;
		d->steadied = false;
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

// A finished batch: the state, how well the current ring fits, and the best hypothesis.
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
	gs_texrender_reset(d->fit_tr);
	if (!gs_texrender_begin(d->fit_tr, FIT_W, FIT_H))
		return;
	gs_ortho(0.0f, (float)FIT_W, 0.0f, (float)FIT_H, -100.0f, 100.0f);
	gs_blend_state_push();
	gs_enable_blending(false);
	set_common(d);
	set_tex(d->p[P_state_tex], d->state[d->cur]);
	gs_effect_set_float(d->p[P_fit_mode], (float)m.mode);
	gs_effect_set_float(d->p[P_fit_r0], (float)(m.r0 * d->ck));
	set_vec2(d->p[P_fit_t0], m.tx * d->ck, m.ty * d->ck);
	while (gs_effect_loop(d->effect, "Fit"))
		gs_draw_sprite(nullptr, 0, FIT_W, FIT_H);
	gs_blend_state_pop();
	gs_texrender_end(d->fit_tr);
	gs_stage_texture(d->stage[i], gs_texrender_get_texture(d->fit_tr));
	m.frame = d->frame;
	m.used = true;
	d->slots[i] = m;
	d->slot_next = (i + 1) % 3;
}

// The region with cones and teammates removed, or the region itself when neither layer is on.
gs_texture_t *clean_tex(Cover *d)
{
	if (d->steadied)
		return gs_texrender_get_texture(d->steady[d->scur]);
	return gs_texrender_get_texture(d->smoothed   ? d->smooth_tr
					: d->painted ? d->paint
					: d->cleaned ? d->clean
						     : d->region);
}

// ------------------------------------------------------------------ the frame

// Detection, state and helper passes: once per frame, even if the source is drawn in several views.
void prepare(Cover *d, double dt)
{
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
	double rw = std::ceil((x1 - rx) / 8) * 8; // multiples of 8 so the 1/4 and 1/8 copies line up
	double rh = std::ceil((y1 - ry) / 8) * 8;

	bool had = d->have_region;
	double prx = d->rx, pry = d->ry, prw = d->rw, prh = d->rh;
	if (!copy_region(d, rx, ry, rw, rh))
		return;
	d->rx = rx, d->ry = ry, d->rw = rw, d->rh = rh;
	d->have_region = true;

	// Reset rigid map atlas only if source resolution or ring geometry changed significantly
	// (sub-pixel auto_fit nudges are absorbed by the 3-DOF Gauss-Newton tracker).
	if (d->sw != d->last_sw || d->sh != d->last_sh || std::abs(cx - d->last_ccx) > 6.0 * k ||
	    std::abs(cy - d->last_ccy) > 6.0 * k || std::abs(R - d->last_cR) > 3.0 * k) {
		d->atlas_reset = true;
		d->mask_ok = false;
		d->steadied = false;
		d->last_sw = d->sw, d->last_sh = d->sh;
		d->last_ccx = cx, d->last_ccy = cy, d->last_cR = R;
	}

	update_state(d, dt);
	if (d->s_blend > 0)
		update_boundary(d, dt);

	bool was_steadied = d->steadied;
	d->cleaned = false;
	d->painted = false;
	d->smoothed = false;
	d->steadied = false;

	if (d->s_mates > 0 || d->s_cones > 0) {
		if (!d->v2_init) {
			clear_tr(d->own[d->ocur], 1, 1);
			clear_tr(d->pose[d->pcur], 2, 1);
			clear_tr(d->atlas_col[d->acur], ATLAS_SZ, ATLAS_SZ);
			clear_tr(d->atlas_meta[d->acur], ATLAS_SZ, ATLAS_SZ);
			d->v2_init = true;
		}
		float do_reset = d->atlas_reset ? 1.0f : 0.0f;

		// 1. 1/8 summary + own player icon & heading finder (works centered or uncentered).
		pass(d, d->small, rw / 8, rh / 8, "Down");
		pass(d, d->own_cand, OWN_CAND_SZ, OWN_CAND_SZ, "OwnCand", [&] {
			set_tex(d->p[P_state_tex], d->state[d->cur]);
			set_tex(d->p[P_small], d->small);
		});
		pass(d, d->own_cells, OWN_CELLS_SZ, OWN_CELLS_SZ, "OwnCells",
		     [&] { set_tex(d->p[P_own_cand], d->own_cand); });
		if (pass(d, d->own[1 - d->ocur], 1, 1, "OwnPick", [&] {
			    set_tex(d->p[P_state_tex], d->state[d->cur]);
			    set_tex(d->p[P_own_cells], d->own_cells);
			    set_tex(d->p[P_own_prev], d->own[d->ocur]);
			    gs_effect_set_float(d->p[P_dt], (float)dt);
		    }))
			d->ocur = 1 - d->ocur;

		// 2. Teammate icon center candidates (always run when cleaning so icons never bake into atlas).
		pass(d, d->cand_tr, rw / 2, rh / 2, "Cand", [&] {
			set_tex(d->p[P_small], d->small);
			set_tex(d->p[P_state_tex], d->state[d->cur]);
			set_tex(d->p[P_own_tex], d->own[d->ocur]);
		});
		pass(d, d->cells_tr, rw / 8, rh / 8, "Cells", [&] { set_tex(d->p[P_cand_tex], d->cand_tr); });

		// 3. 100% GPU 3-DOF rigid map registration (360-deg coarse search + 4x damped Gauss-Newton).
		pass(d, d->feat_cur, FEAT_SZ, FEAT_SZ, "Feat", [&] {
			set_tex(d->p[P_state_tex], d->state[d->cur]);
			set_tex(d->p[P_own_tex], d->own[d->ocur]);
			set_tex(d->p[P_cells_tex], d->cells_tr);
		});
		pass(d, d->atlas_feat, ATLAS_FEAT_SZ, ATLAS_FEAT_SZ, "AtlasFeat",
		     [&] { set_tex(d->p[P_atlas_meta], d->atlas_meta[d->acur]); });
		pass(d, d->pose_coarse, COARSE_N, 1, "PoseCoarse", [&] {
			set_tex(d->p[P_state_tex], d->state[d->cur]);
			set_tex(d->p[P_feat_cur], d->feat_cur);
			set_tex(d->p[P_atlas_feat], d->atlas_feat);
			set_tex(d->p[P_pose_prev], d->pose[d->pcur]);
			gs_effect_set_float(d->p[P_atlas_reset], do_reset);
		});
		pass(d, d->pose_tmp[0], 2, 1, "PosePick", [&] {
			set_tex(d->p[P_state_tex], d->state[d->cur]);
			set_tex(d->p[P_pose_prev], d->pose[d->pcur]);
			set_tex(d->p[P_pose_coarse], d->pose_coarse);
			gs_effect_set_float(d->p[P_atlas_reset], do_reset);
			gs_effect_set_float(d->p[P_dt], (float)dt);
		});
		// Values > 1.5 encode (2.0 + damping) on the final iteration so GNSolve updates bad_t once per frame.
		static const float gn_steps[4] = {0.90f, 0.75f, 0.60f, 2.50f};
		gs_texrender_t *gn_in = d->pose_tmp[0];
		for (int it = 0; it < 4; it++) {
			gs_texrender_t *gn_out = (it == 3) ? d->pose[1 - d->pcur] : d->pose_tmp[(it + 1) & 1];
			pass(d, d->gn_red, GN_W, GN_H, "GNReduce", [&] {
				set_tex(d->p[P_feat_cur], d->feat_cur);
				set_tex(d->p[P_atlas_feat], d->atlas_feat);
				set_tex(d->p[P_pose_tex], gn_in);
			});
			pass(d, gn_out, 2, 1, "GNSolve", [&] {
				set_tex(d->p[P_state_tex], d->state[d->cur]);
				set_tex(d->p[P_gn_red], d->gn_red);
				set_tex(d->p[P_pose_tex], gn_in);
				gs_effect_set_float(d->p[P_atlas_reset], do_reset);
				gs_effect_set_float(d->p[P_gn_step], gn_steps[it]);
				gs_effect_set_float(d->p[P_dt], (float)dt);
			});
			gn_in = gn_out;
		}
		d->pcur = 1 - d->pcur;

		// 4. Motion-compensated teammate mask & atlas-aware vision cone mask.
		bool masked = update_mask(d, dt);
		pass(d, d->cone_tr, rw, rh, "ConeMask", [&] {
			set_tex(d->p[P_state_tex], d->state[d->cur]);
			set_tex(d->p[P_own_tex], d->own[d->ocur]);
			set_tex(d->p[P_pose_tex], d->pose[d->pcur]);
			set_tex(d->p[P_atlas_meta], d->atlas_meta[d->acur]);
		});

		// 5. Update online Rigid Clean Map Atlas (canonical color + interior/outline/site meta).
		bool ac_ok = pass(d, d->atlas_col[1 - d->acur], ATLAS_SZ, ATLAS_SZ, "AtlasColUpdate", [&] {
			set_tex(d->p[P_state_tex], d->state[d->cur]);
			set_tex(d->p[P_own_tex], d->own[d->ocur]);
			set_tex(d->p[P_mask_tex], d->mask[d->mcur]);
			set_tex(d->p[P_cone_tex], d->cone_tr);
			set_tex(d->p[P_pose_tex], d->pose[d->pcur]);
			set_tex(d->p[P_atlas_col], d->atlas_col[d->acur]);
			gs_effect_set_float(d->p[P_atlas_reset], do_reset);
			gs_effect_set_float(d->p[P_dt], (float)dt);
		});
		bool am_ok = pass(d, d->atlas_meta[1 - d->acur], ATLAS_SZ, ATLAS_SZ, "AtlasMetaUpdate", [&] {
			set_tex(d->p[P_state_tex], d->state[d->cur]);
			set_tex(d->p[P_own_tex], d->own[d->ocur]);
			set_tex(d->p[P_mask_tex], d->mask[d->mcur]);
			set_tex(d->p[P_cone_tex], d->cone_tr);
			set_tex(d->p[P_pose_tex], d->pose[d->pcur]);
			set_tex(d->p[P_atlas_meta], d->atlas_meta[d->acur]);
			gs_effect_set_float(d->p[P_atlas_reset], do_reset);
			gs_effect_set_float(d->p[P_dt], (float)dt);
		});
		if (ac_ok && am_ok) {
			d->acur = 1 - d->acur;
			d->atlas_reset = false;
		}

		// 6. Clean pass: removes teammate vision cones (preferring atlas) & writes teammate hole mask.
		d->cleaned = pass(d, d->clean, rw, rh, "Clean", [&] {
			set_tex(d->p[P_state_tex], d->state[d->cur]);
			set_tex(d->p[P_small], d->small);
			set_tex(d->p[P_own_tex], d->own[d->ocur]);
			set_tex(d->p[P_mask_tex], d->mask[d->mcur]);
			set_tex(d->p[P_cone_tex], d->cone_tr);
			set_tex(d->p[P_pose_tex], d->pose[d->pcur]);
			set_tex(d->p[P_atlas_col], d->atlas_col[d->acur]);
			gs_effect_set_float(d->p[P_mask_valid], masked ? 1.0f : 0.0f);
		});

		// 7. Shadow-free background + clean map color pyramids, then Atlas-primary + Structural-Chord Paint.
		if (d->cleaned && d->s_mates > 0) {
			int pw[PYR_LVLS], ph[PYR_LVLS];
			pw[0] = (int)rw, ph[0] = (int)rh;
			for (int l = 1; l < PYR_LVLS; l++) {
				pw[l] = std::max(1, (pw[l - 1] + 1) / 2);
				ph[l] = std::max(1, (ph[l - 1] + 1) / 2);
			}
			pass(d, d->pyr_m[0], pw[0], ph[0], "PyrSeedMap", [&] { set_tex(d->p[P_clean], d->clean); });
			pass(d, d->pyr_b[0], pw[0], ph[0], "PyrSeedBg", [&] { set_tex(d->p[P_clean], d->clean); });
			for (int l = 1; l < PYR_LVLS; l++) {
				double tx = 1.0 / pw[l - 1], ty = 1.0 / ph[l - 1];
				pass(d, d->pyr_m[l], pw[l], ph[l], "PyrDown", [&] {
					set_tex(d->p[P_pyr_map], d->pyr_m[l - 1]);
					set_vec2(d->p[P_pyr_texel], tx, ty);
				});
				pass(d, d->pyr_b[l], pw[l], ph[l], "PyrDown", [&] {
					set_tex(d->p[P_pyr_map], d->pyr_b[l - 1]);
					set_vec2(d->p[P_pyr_texel], tx, ty);
				});
			}
			for (int l = PYR_LVLS - 2; l >= 0; l--) {
				gs_texrender_t *cm = (l == PYR_LVLS - 2) ? d->pyr_m[PYR_LVLS - 1] : d->pyr_mu[l + 1];
				gs_texrender_t *cb = (l == PYR_LVLS - 2) ? d->pyr_b[PYR_LVLS - 1] : d->pyr_bu[l + 1];
				pass(d, d->pyr_mu[l], pw[l], ph[l], "PyrUp", [&] {
					set_tex(d->p[P_pyr_map], d->pyr_m[l]);
					set_tex(d->p[P_pyr_map_up], cm);
				});
				pass(d, d->pyr_bu[l], pw[l], ph[l], "PyrUp", [&] {
					set_tex(d->p[P_pyr_map], d->pyr_b[l]);
					set_tex(d->p[P_pyr_map_up], cb);
				});
			}
			d->painted = pass(d, d->paint, rw, rh, "Paint", [&] {
				set_tex(d->p[P_clean], d->clean);
				set_tex(d->p[P_pyr_map_up], d->pyr_mu[0]);
				set_tex(d->p[P_pyr_bg_up], d->pyr_bu[0]);
				set_tex(d->p[P_pose_tex], d->pose[d->pcur]);
				set_tex(d->p[P_atlas_col], d->atlas_col[d->acur]);
				set_tex(d->p[P_atlas_meta], d->atlas_meta[d->acur]);
			});
			if (d->painted) {
				d->smoothed = pass(d, d->smooth_tr, rw, rh, "Smooth",
						   [&] { set_tex(d->p[P_clean], d->paint); });
			}
		}

		// 8. Motion-compensated Steady pass (suppresses edited-region flicker without smearing).
		if (d->cleaned) {
			gs_texture_t *cur = clean_tex(d);
			bool ok_prev = was_steadied && had;
			if (pass(d, d->steady[1 - d->scur], rw, rh, "Steady", [&] {
				    gs_effect_set_texture(d->p[P_clean], cur);
				    set_tex(d->p[P_hist_prev], d->steady[d->scur]);
				    set_tex(d->p[P_pose_tex], d->pose[d->pcur]);
				    set_tex(d->p[P_mask_tex], d->mask[d->mcur]);
				    set_tex(d->p[P_cone_tex], d->cone_tr);
				    set_vec2(d->p[P_mask_origin], prx, pry);
				    set_vec2(d->p[P_mask_size], prw > 0 ? prw : 1, prh > 0 ? prh : 1);
				    gs_effect_set_float(d->p[P_mask_valid], ok_prev ? 1.0f : 0.0f);
				    gs_effect_set_float(d->p[P_dt], (float)dt);
			    })) {
				d->scur = 1 - d->scur;
				d->steadied = true;
			}
		}
	} else {
		d->mask_ok = false;
		d->atlas_reset = true;
	}

	// The blur (sigma ~0.7x the slider) is made at the size where it spans 1-2 texels: the cleaned
	// map is halved down to there (one tap per texel), blurred across and down with 9 taps, and
	// Combined reads it with one bilinear tap. Below ~1.4 px it is a small tent instead.
	d->blur_mode = 0;
	d->blur_tex = nullptr;
	if (d->s_blend > 0 && d->s_blend < 1 && d->blur > 0) {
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
	d->status_ns = os_gettime_ns();
}

// The Combined pass's parameters, for the box (bx0, by0) .. (bx1, by1).
void set_combined(Cover *d, double bx0, double by0, double bx1, double by1, bool out_linear)
{
	set_common(d);
	set_tex(d->p[P_state_tex], d->state[d->cur]);
	set_tex(d->p[P_bnd], d->bnd[d->bcur]);
	gs_effect_set_texture(d->p[P_clean], clean_tex(d));
	gs_effect_set_texture(d->p[P_blur_small], d->blur_tex ? d->blur_tex : clean_tex(d));
	set_tex(d->p[P_mask_tex], d->mask_ok ? d->mask[d->mcur] : d->region);
	gs_effect_set_float(d->p[P_mask_valid], d->mask_ok ? 1.0f : 0.0f);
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
	gs_blend_state_push();
	gs_enable_blending(true);
	gs_blend_function_separate(GS_BLEND_SRCALPHA, GS_BLEND_INVSRCALPHA, GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
	gs_matrix_push();
	gs_matrix_translate3f((float)bx0, (float)by0, 0.0f);
	while (gs_effect_loop(d->effect, "Combined"))
		gs_draw_sprite(nullptr, 0, (uint32_t)(bx1 - bx0), (uint32_t)(by1 - by0));
	gs_matrix_pop();
	gs_blend_state_pop();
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
	obs_data_set_default_int(s, "blend", 20);
	obs_data_set_default_int(s, "mates", 100);
	obs_data_set_default_int(s, "cones", 100);
	obs_data_set_default_bool(s, "keep_own", false);
	obs_data_set_default_int(s, "img", 0);
	obs_data_set_default_string(s, "image", "");
	obs_data_set_default_double(s, "img_scale", 1.0);
	obs_data_set_default_bool(s, "img_round", true);
	obs_data_set_default_double(s, "blur", 2.0);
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
	d->s_cones = obs_data_get_int(s, "cones") / 100.0;
	d->keep_own = obs_data_get_bool(s, "keep_own");
	d->blur = obs_data_get_double(s, "blur");
	d->smooth = obs_data_get_double(s, "smooth");
	d->detail = obs_data_get_double(s, "detail");
	d->hold = obs_data_get_double(s, "hold");
	d->cx = obs_data_get_double(s, "cx");
	d->cy = obs_data_get_double(s, "cy");
	d->radius = obs_data_get_double(s, "radius");
	d->debug = obs_data_get_bool(s, "debug");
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
	obs_property_t *l = obs_properties_add_list(p, key, label, OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	for (int pct = 0; pct <= 100; pct += 10)
		obs_property_list_add_int(l, pct == 0 ? "Off" : (std::to_string(pct) + "%").c_str(), pct);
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
	percent_list(p, "cones", "Hide vision cones");
	obs_properties_add_bool(p, "keep_own", "   Vision cones: keep my own cone (hide only teammates')");
	percent_list(p, "mates", "Hide teammates");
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
		"Show probes (cyan ring = where it looks; green/yellow/red = ring found; magenta = teammates)");
	return p;
}

} // namespace

void stop_covers()
{
	// A big GIF can take a few seconds: decoding stops between frames when asked.
	stop_decoding = true;
	for (int i = 0; i < 100 && decoders > 0; i++)
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	if (decoders > 0)
		obs_log(LOG_WARNING, "an image is still being decoded while unloading");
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
