// The settings page's side in the plugin (see settings.hpp): the live state of every Map Cover
// filter, partial updates through obs_source_update(), the before/after preview, and actions
// (turn on or off, add the filter to a source, reset).
//
// GET  /settings/api/state                 everything the page shows
// GET  /settings/api/snapshot?f=<uuid>     the preview: 2*SNAP x SNAP RGBA (204: not drawing)
// POST /settings/api/update                {"f": uuid, "patch": {...}}: only the keys that changed
// POST /settings/api/action                {"act": "enable" | "toggle_all" | "add" | "reset" | "image_clear", ...}
// POST /settings/api/image?f=<uuid>        the body is a picture or GIF: saved to the plugin's config
//                                          folder (images/) and put over the minimap
// GET  /settings/api/image?f=<uuid>        that picture, for the page's thumbnail
#include "settings.hpp"
#include "cover.hpp"
#include "maps.hpp"
#include "util.hpp"

#include <obs-frontend-api.h>
#include <util/platform.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace mapcover {

namespace {

obs_hotkey_id toggle_hotkey = OBS_INVALID_HOTKEY_ID;

HttpResp json_resp(const std::string &body, int status = 200)
{
	HttpResp r;
	r.status = status;
	r.body = body;
	return r;
}

HttpResp fail(int status, const std::string &msg)
{
	return json_resp("{\"error\":" + jstr(msg) + "}", status);
}

// Runs fn on OBS's UI thread and waits for it (at most 3 s; false if it didn't run).
bool run_on_ui(std::function<void()> fn)
{
	if (server::is_stopping())
		return false;
	struct State {
		std::mutex mu;
		std::condition_variable cv;
		bool done = false;
		std::function<void()> fn;
	};
	auto st = std::make_shared<State>();
	st->fn = std::move(fn);
	auto *heap = new std::shared_ptr<State>(st);
	obs_queue_task(
		OBS_TASK_UI,
		[](void *p) {
			auto *hp = static_cast<std::shared_ptr<State> *>(p);
			std::shared_ptr<State> s = std::move(*hp);
			delete hp;
			s->fn();
			{
				std::lock_guard<std::mutex> g(s->mu);
				s->done = true;
			}
			s->cv.notify_all();
		},
		heap, false);
	std::unique_lock<std::mutex> lk(st->mu);
	for (int i = 0; i < 30; i++) {
		if (st->cv.wait_for(lk, std::chrono::milliseconds(100), [&] { return st->done; }))
			return true;
		if (server::is_stopping())
			return false;
	}
	return st->done;
}

std::string uuid_of(obs_source_t *s)
{
	const char *u = s ? obs_source_get_uuid(s) : nullptr;
	return u ? u : "";
}

// The Map Cover filter with this uuid (a reference), or null.
SourceRef find_cover(const std::string &uuid)
{
	SourceRef found;
	for (obs_source_t *f : all_covers()) {
		if (!found && uuid_of(f) == uuid)
			found.reset(obs_source_get_ref(f));
		obs_source_release(f);
	}
	return found;
}

std::string num(double v)
{
	char b[32];
	snprintf(b, sizeof b, "%.4g", std::isfinite(v) ? v : 0.0);
	return b;
}

// "Ctrl + Shift + M", or "" while it isn't bound.
std::string hotkey_text()
{
	if (toggle_hotkey == OBS_INVALID_HOTKEY_ID)
		return "";
	obs_data_array_t *a = obs_hotkey_save(toggle_hotkey);
	std::string out;
	for (size_t i = 0; a && i < obs_data_array_count(a); i++) {
		Data b(obs_data_array_item(a, i));
		std::string key = str(b.get(), "key");
		if (key.empty())
			continue;
		std::string t;
		if (obs_data_get_bool(b.get(), "control"))
			t += "Ctrl + ";
		if (obs_data_get_bool(b.get(), "alt"))
			t += "Alt + ";
		if (obs_data_get_bool(b.get(), "shift"))
			t += "Shift + ";
		if (obs_data_get_bool(b.get(), "command"))
			t += "Win + ";
		const char *nm = obs_key_to_name(obs_key_from_name(key.c_str()));
		std::string name = nm && *nm ? nm : key;
		if (name.rfind("OBS_KEY_", 0) == 0)
			name = name.substr(8);
		t += name;
		out += (out.empty() ? "" : ", ") + t;
	}
	obs_data_array_release(a);
	return out;
}

const char *SETTING_KEYS_INT[] = {"blend", "mates", "img"};
const char *SETTING_KEYS_BOOL[] = {"auto", "debug", "img_round", "show_self"};
struct Range {
	const char *key;
	double lo, hi;
} SETTING_RANGES[] = {
	{"blur", 0, 16}, {"smooth", 0, 1}, {"detail", 0, 1}, {"img_scale", 0.5, 1.5},
	{"hold", 0, 5},  {"cx", 0, 1920},  {"cy", 0, 1080},  {"radius", 50, 540},
};

std::string settings_json(obs_source_t *f)
{
	Data s(obs_source_get_settings(f));
	std::string o = "{";
	for (auto k : SETTING_KEYS_INT)
		o += std::string(o.size() > 1 ? "," : "") + "\"" + k +
		     "\":" + std::to_string(obs_data_get_int(s.get(), k));
	for (auto k : SETTING_KEYS_BOOL)
		o += std::string(",\"") + k + "\":" + (obs_data_get_bool(s.get(), k) ? "true" : "false");
	for (auto &r : SETTING_RANGES)
		o += std::string(",\"") + r.key + "\":" + num(obs_data_get_double(s.get(), r.key));
	// your image: only its file name (it's picked through POST image, never by path)
	std::string img = obs_data_get_string(s.get(), "image");
	size_t slash = img.find_last_of("/\\");
	o += ",\"image\":" + jstr(slash == std::string::npos ? img : img.substr(slash + 1));
	return o + "}";
}

std::string cover_json(obs_source_t *f)
{
	CoverStatus st = cover_status(f);
	std::string o =
		"{\"uuid\":" + jstr(uuid_of(f)) + ",\"name\":" + jstr(st.name) + ",\"parent\":" + jstr(st.parent);
	obs_source_t *parent = obs_filter_get_parent(f);
	o += ",\"parent_uuid\":" + jstr(uuid_of(parent));
	o += std::string(",\"enabled\":") + (st.enabled ? "true" : "false");
	o += std::string(",\"showing\":") + (st.showing ? "true" : "false");
	o += std::string(",\"active\":") + (st.active ? "true" : "false");
	o += ",\"age\":" + num(std::min(st.age_s, 1e6));
	o += ",\"seen\":" + std::to_string(st.seen) + ",\"absent\":" + num(st.absent_s) + ",\"fit\":" + num(st.fit);
	o += std::string(",\"searching\":") + (st.searching ? "true" : "false");
	o += ",\"width\":" + std::to_string(st.width) + ",\"height\":" + std::to_string(st.height);
	o += std::string(",\"img_ok\":") + (st.img_ok ? "true" : "false");
	o += ",\"img_w\":" + std::to_string(st.img_w) + ",\"img_h\":" + std::to_string(st.img_h);
	o += ",\"map\":" + jstr(st.map) + std::string(",\"map_by_log\":") + (st.map_by_log ? "true" : "false");
	o += ",\"track\":" + std::to_string(st.track) + ",\"match\":" + num(st.match);
	o += ",\"settings\":" + settings_json(f);
	return o + "}";
}

// The sources the filter can go on (for "Add Map Cover to..."): inputs with video, game
// captures first.
std::string sources_json()
{
	struct Src {
		std::string name, uuid, kind, id;
		bool has = false;
	};
	std::vector<Src> list;
	obs_enum_sources(
		[](void *p, obs_source_t *s) {
			uint32_t flags = obs_source_get_output_flags(s);
			if (!(flags & OBS_SOURCE_VIDEO))
				return true;
			Src x;
			x.name = obs_source_get_name(s) ? obs_source_get_name(s) : "";
			x.uuid = uuid_of(s);
			const char *id = obs_source_get_unversioned_id(s);
			x.id = id ? id : "";
			const char *dn = obs_source_get_display_name(obs_source_get_id(s));
			x.kind = dn ? dn : x.id;
			obs_source_enum_filters(
				s,
				[](obs_source_t *, obs_source_t *f, void *p2) {
					const char *fid = obs_source_get_unversioned_id(f);
					if (fid && strcmp(fid, filter_id()) == 0)
						static_cast<Src *>(p2)->has = true;
				},
				&x);
			static_cast<std::vector<Src> *>(p)->push_back(x);
			return true;
		},
		&list);
	auto rank = [](const Src &s) {
		return s.id == "game_capture" ? 0 : s.id == "window_capture" ? 1 : s.id == "monitor_capture" ? 2 : 3;
	};
	std::stable_sort(list.begin(), list.end(), [&](const Src &a, const Src &b) { return rank(a) < rank(b); });
	std::string o = "[";
	for (auto &s : list) {
		o += std::string(o.size() > 1 ? "," : "") + "{\"name\":" + jstr(s.name) + ",\"uuid\":" + jstr(s.uuid) +
		     ",\"kind\":" + jstr(s.kind) + ",\"id\":" + jstr(s.id) + ",\"has\":" + (s.has ? "true" : "false") +
		     "}";
	}
	return o + "]";
}

HttpResp handle_state()
{
	std::string covers = "[";
	for (obs_source_t *f : all_covers()) {
		covers += std::string(covers.size() > 1 ? "," : "") + cover_json(f);
		obs_source_release(f);
	}
	covers += "]";
	std::string o = "{\"version\":" + jstr(PLUGIN_VERSION) + ",\"hotkey\":" + jstr(hotkey_text());
	o += ",\"collection\":";
	char *coll = obs_frontend_get_current_scene_collection();
	o += jstr(coll ? coll : "");
	bfree(coll);
	maps::Status ms = maps::status();
	o += ",\"maps\":{\"log\":" + std::string(ms.log ? "true" : "false") + ",\"map\":" + jstr(ms.map) +
	     ",\"known\":" + std::to_string(ms.known) + ",\"ready\":" + std::to_string(ms.ready) +
	     ",\"error\":" + jstr(ms.error) + "}";
	o += ",\"covers\":" + covers + ",\"sources\":" + sources_json() + "}";
	return json_resp(o);
}

HttpResp handle_snapshot(const HttpReq &r)
{
	SourceRef f = find_cover(r.q("f"));
	if (!f)
		return fail(404, "no such filter");
	std::vector<uint8_t> px;
	HttpResp out;
	if (!cover_snapshot(f.get(), px, 400) || px.size() != (size_t)2 * SNAP * SNAP * 4) {
		out.status = 204;
		out.type = "text/plain";
		return out;
	}
	out.type = "application/octet-stream";
	out.body.assign((const char *)px.data(), px.size());
	return out;
}

// Only known keys, clamped to what the filter's own properties allow.
Data clean_patch(obs_data_t *in)
{
	Data out = data_new();
	if (!in)
		return out;
	for (auto k : SETTING_KEYS_INT)
		if (obs_data_has_user_value(in, k)) {
			long long v = obs_data_get_int(in, k);
			v = std::clamp<long long>((v + 5) / 10 * 10, 0, 100);
			obs_data_set_int(out.get(), k, v);
		}
	for (auto k : SETTING_KEYS_BOOL)
		if (obs_data_has_user_value(in, k))
			obs_data_set_bool(out.get(), k, obs_data_get_bool(in, k));
	for (auto &rg : SETTING_RANGES)
		if (obs_data_has_user_value(in, rg.key)) {
			double v = obs_data_get_double(in, rg.key);
			if (std::isfinite(v))
				obs_data_set_double(out.get(), rg.key, std::clamp(v, rg.lo, rg.hi));
		}
	return out;
}

HttpResp handle_update(const HttpReq &r)
{
	Data d = data_json(r.body);
	if (!d)
		return fail(400, "bad json");
	std::string uuid = str(d.get(), "f");
	obs_data_t *raw = obs_data_get_obj(d.get(), "patch");
	Data patch = clean_patch(raw);
	obs_data_release(raw);
	std::string err;
	if (!run_on_ui([&] {
		    SourceRef f = find_cover(uuid);
		    if (!f) {
			    err = "That filter isn't there any more.";
			    return;
		    }
		    obs_source_update(f.get(), patch.get());
	    }))
		return fail(503, "OBS is busy or closing");
	return err.empty() ? json_resp("{\"ok\":true}") : fail(404, err);
}

// ------------------------------------------------------------------ your image

// What kind of picture the bytes are (by their first bytes, not a name): its type and file
// extension, or nullptr.
const char *image_kind(const std::string &b, std::string &ext)
{
	auto at = [&](size_t i, const char *m, size_t n) {
		return b.size() >= i + n && memcmp(b.data() + i, m, n) == 0;
	};
	if (at(0, "\x89PNG\r\n\x1a\n", 8))
		return ext = "png", "image/png";
	if (at(0, "\xff\xd8\xff", 3))
		return ext = "jpg", "image/jpeg";
	if (at(0, "GIF87a", 6) || at(0, "GIF89a", 6))
		return ext = "gif", "image/gif";
	if (at(0, "RIFF", 4) && at(8, "WEBP", 4))
		return ext = "webp", "image/webp";
	if (at(0, "BM", 2))
		return ext = "bmp", "image/bmp";
	return nullptr;
}

std::string images_dir()
{
	return config_path("images");
}

bool read_binary(const std::string &path, std::string &out, size_t most)
{
	FILE *fp = os_fopen(path.c_str(), "rb");
	if (!fp)
		return false;
	out.clear();
	char buf[65536];
	size_t n;
	while ((n = fread(buf, 1, sizeof buf, fp)) > 0 && out.size() <= most)
		out.append(buf, n);
	fclose(fp);
	return out.size() <= most;
}

// The filter has tried to load this file (OBS updates a filter on its next frame, then it's decoded
// on a thread of its own), or false after a while.
bool wait_for_load(const std::string &uuid, const std::string &path, bool &ok, bool &too_big)
{
	for (int i = 0; i < 160; i++) { // (12 s: a big GIF takes a while)
		SourceRef f = find_cover(uuid);
		if (!f)
			return false;
		CoverStatus st = cover_status(f.get());
		if (st.img_file == path) {
			ok = st.img_ok;
			too_big = st.img_too_big;
			return true;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(75));
	}
	return false;
}

HttpResp handle_image_get(const HttpReq &r)
{
	std::string path;
	if (!run_on_ui([&] {
		    SourceRef f = find_cover(r.q("f"));
		    if (f) {
			    Data st(obs_source_get_settings(f.get()));
			    path = obs_data_get_string(st.get(), "image");
		    }
	    }))
		return fail(503, "OBS is busy or closing");
	std::string body, ext;
	if (path.empty() || !read_binary(path, body, 32u << 20))
		return fail(404, "no picture");
	const char *mime = image_kind(body, ext);
	if (!mime)
		return fail(404, "no picture");
	HttpResp out;
	out.type = mime;
	out.body = std::move(body);
	return out;
}

HttpResp handle_image_upload(const HttpReq &r)
{
	std::string ext;
	if (!image_kind(r.body, ext))
		return fail(415, "That isn't a picture Map Cover can use. Pick a PNG, JPG, GIF or WebP.");
	std::string dir = images_dir();
	if (dir.empty() || os_mkdirs(dir.c_str()) == MKDIR_ERROR)
		return fail(500, "Couldn't make the folder for pictures.");
	std::random_device rd;
	char name[64];
	snprintf(name, sizeof name, "image-%llx-%04x.%s", (unsigned long long)(os_gettime_ns() / 1000000),
		 rd() & 0xffff, ext.c_str());
	std::string path = dir + "/" + name;
	FILE *fp = os_fopen(path.c_str(), "wb");
	bool wrote = fp && fwrite(r.body.data(), 1, r.body.size(), fp) == r.body.size();
	if (fp)
		wrote = fclose(fp) == 0 && wrote;
	if (!wrote) {
		os_unlink(path.c_str());
		return fail(500, "Couldn't save the picture (is the disk full?).");
	}

	std::string uuid = r.q("f"), err, old;
	long long old_img = 0;
	bool ran = run_on_ui([&] {
		SourceRef f = find_cover(uuid);
		if (!f) {
			err = "That filter isn't there any more.";
			return;
		}
		Data cur(obs_source_get_settings(f.get()));
		old = obs_data_get_string(cur.get(), "image");
		old_img = obs_data_get_int(cur.get(), "img");
		Data patch = data_new();
		obs_data_set_string(patch.get(), "image", path.c_str());
		if (old_img <= 0)
			obs_data_set_int(patch.get(), "img", 100); // a new picture is meant to be seen
		obs_source_update(f.get(), patch.get());
	});
	if (!ran)
		return fail(503, "OBS is busy or closing");
	if (!err.empty()) {
		os_unlink(path.c_str());
		return fail(404, err);
	}
	bool ok = true, too_big = false;
	if (wait_for_load(uuid, path, ok, too_big) && !ok) {
		// OBS can't read it after all: back to what was there
		run_on_ui([&] {
			SourceRef f = find_cover(uuid);
			if (!f)
				return;
			Data back = data_new();
			obs_data_set_string(back.get(), "image", old.c_str());
			obs_data_set_int(back.get(), "img", old_img);
			obs_source_update(f.get(), back.get());
		});
		os_unlink(path.c_str());
		if (too_big)
			return fail(
				415,
				"That picture is too big. Use one up to 16384 px a side, or up to 4096 x 4096 for an animated GIF.");
		return fail(415, "OBS couldn't open that picture. Try saving it as a PNG, JPG or GIF.");
	}
	return json_resp("{\"ok\":true}"); // (the old picture stays until tidy_images finds it unused)
}

HttpResp handle_action(const HttpReq &r)
{
	Data d = data_json(r.body);
	if (!d)
		return fail(400, "bad json");
	std::string act = str(d.get(), "act");
	std::string err, made;
	bool on = obs_data_get_bool(d.get(), "on");
	std::string uuid = str(d.get(), "f"), src = str(d.get(), "source");
	Data preset(obs_data_get_obj(d.get(), "settings"));
	Data clean = clean_patch(preset.get());

	bool ran = false;
	if (act == "enable") {
		ran = run_on_ui([&] {
			SourceRef f = find_cover(uuid);
			if (!f) {
				err = "That filter isn't there any more.";
				return;
			}
			obs_source_set_enabled(f.get(), on);
		});
	} else if (act == "toggle_all") {
		ran = run_on_ui([&] { on = toggle_covers(); });
	} else if (act == "reset") {
		// back to the defaults, but keep the ring it found
		ran = run_on_ui([&] {
			SourceRef f = find_cover(uuid);
			if (!f) {
				err = "That filter isn't there any more.";
				return;
			}
			Data cur(obs_source_get_settings(f.get()));
			Data keep = data_new();
			for (const char *k : {"cx", "cy", "radius"})
				obs_data_set_double(keep.get(), k, obs_data_get_double(cur.get(), k));
			obs_source_reset_settings(f.get(), keep.get());
		});
	} else if (act == "image_clear") {
		ran = run_on_ui([&] {
			SourceRef f = find_cover(uuid);
			if (!f) {
				err = "That filter isn't there any more.";
				return;
			}
			Data patch = data_new();
			obs_data_set_string(patch.get(), "image", "");
			obs_data_set_int(patch.get(), "img", 0);
			obs_source_update(f.get(), patch.get());
		});
	} else if (act == "add") {
		// Map Cover on this source (at the end of its filters, so it covers what they made)
		ran = run_on_ui([&] {
			SourceRef s(obs_get_source_by_uuid(src.c_str()));
			if (!s || !(obs_source_get_output_flags(s.get()) & OBS_SOURCE_VIDEO)) {
				err = "That source isn't there any more.";
				return;
			}
			std::string name = "Valorant Map Cover";
			for (int i = 2;; i++) {
				obs_source_t *e = obs_source_get_filter_by_name(s.get(), name.c_str());
				if (!e)
					break;
				obs_source_release(e);
				name = "Valorant Map Cover " + std::to_string(i);
			}
			SourceRef f(obs_source_create(filter_id(), name.c_str(), clean.get(), nullptr));
			if (!f) {
				err = "OBS couldn't make the filter.";
				return;
			}
			obs_source_filter_add(s.get(), f.get());
			made = uuid_of(f.get());
		});
	} else {
		return fail(400, "unknown action");
	}
	if (!ran)
		return fail(503, "OBS is busy or closing");
	if (!err.empty())
		return fail(404, err);
	std::string o = "{\"ok\":true";
	if (act == "toggle_all")
		o += std::string(",\"on\":") + (on ? "true" : "false");
	if (!made.empty())
		o += ",\"f\":" + jstr(made);
	return json_resp(o + "}");
}

std::string url_encode(const std::string &s)
{
	static const char *hex = "0123456789ABCDEF";
	std::string o;
	for (unsigned char c : s) {
		if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
			o += (char)c;
		} else {
			o += '%';
			o += hex[c >> 4];
			o += hex[c & 15];
		}
	}
	return o;
}

} // namespace

HttpResp settings_api(const HttpReq &r)
{
	std::string what = r.path.substr(14); // after /settings/api/
	if (r.method == "GET") {
		if (what == "state")
			return handle_state();
		if (what == "snapshot")
			return handle_snapshot(r);
		if (what == "image")
			return handle_image_get(r);
		return fail(404, "unknown");
	}
	if (r.method == "POST") {
		if (what == "update")
			return handle_update(r);
		if (what == "action")
			return handle_action(r);
		if (what == "image")
			return handle_image_upload(r);
		return fail(404, "unknown");
	}
	return fail(405, "method");
}

void tidy_images()
{
	// Pictures the page saved that no scene collection names any more (replaced, removed, or their
	// filter deleted). Only at start, when every collection on disk is up to date: a duplicated
	// collection may still use a picture this one replaced.
	std::string dir = images_dir();
	std::string conf = config_path(""); // .../obs-studio/plugin_config/mapcover/
	size_t cut = conf.find_last_of("/\\", conf.size() >= 2 ? conf.size() - 2 : 0);
	cut = cut == std::string::npos ? cut : conf.find_last_of("/\\", cut - 1);
	if (dir.empty() || cut == std::string::npos)
		return;
	std::string scenes = conf.substr(0, cut + 1) + "basic/scenes";
	std::vector<std::string> pics;
	std::string named; // every collection's text
	bool unreadable = false;
	auto each = [](const std::string &folder, const std::function<void(const std::string &)> &fn) {
		os_dir_t *d = os_opendir(folder.c_str());
		if (!d)
			return false;
		while (os_dirent *e = os_readdir(d))
			if (!e->directory)
				fn(e->d_name);
		os_closedir(d);
		return true;
	};
	each(dir, [&](const std::string &n) {
		if (n.rfind("image-", 0) == 0)
			pics.push_back(n);
	});
	if (pics.empty())
		return;
	bool found = each(scenes, [&](const std::string &n) {
		if (n.find(".json") == std::string::npos)
			return;
		std::string text;
		if (read_binary(scenes + "/" + n, text, 256u << 20))
			named += text;
		else
			unreadable = true;
	});
	if (!found || unreadable || named.empty())
		return; // can't tell: keep everything
	int gone = 0;
	for (auto &n : pics)
		if (named.find(n) == std::string::npos && os_unlink((dir + "/" + n).c_str()) == 0)
			gone++;
	if (gone)
		obs_log(LOG_INFO, "removed %d picture(s) no scene collection uses", gone);
}

void open_settings(const std::string &which)
{
	if (!server::start())
		return;
	std::string url = server::base_url() + "/settings/?k=" + server::key();
	if (!which.empty())
		url += "#" + url_encode(which);
	open_url(url);
}

void set_toggle_hotkey(obs_hotkey_id id)
{
	toggle_hotkey = id;
}

} // namespace mapcover
