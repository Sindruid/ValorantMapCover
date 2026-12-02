// Valorant's maps: the catalog, the minimap pictures, Valorant's log, and the data the GPU and the
// CPU search use (see maps.hpp).
#include "maps.hpp"
#include "net.hpp"
#include "picture.hpp"
#include "util.hpp"

#include <obs.h>
#include <util/platform.h>

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <ctime>
#include <map>
#include <mutex>
#include <thread>

namespace mapcover::maps {

namespace {

constexpr const char *CATALOG_URL = "https://valorant-api.com/v1/maps";
constexpr double CATALOG_MAX_AGE_S = 7 * 24 * 3600.0;
constexpr double CATALOG_RETRY_S = 3600.0;   // an unknown map in the log asks again at most hourly
constexpr double LOG_POLL_S = 0.5;
constexpr int64_t LOG_FIRST_READ = 4 << 20; // on first opening the log, its last 4 MB
constexpr size_t KEEP_FULL = 2;

struct Entry {
	std::string uuid, key, name, icon;
};

std::mutex mx; // everything below
std::condition_variable cv;
std::thread worker;
std::atomic<bool> stopping{false};
bool running = false;

std::vector<Entry> catalog;
double catalog_time = 0;     // when it was fetched (unix seconds)
double catalog_tried = -1e9; // now_s() of the last fetch
std::string catalog_error;
std::map<std::string, bool> have_icon;

std::string cur_key, cur_uuid;
uint64_t cur_epoch = 0;
bool log_found = false;

std::vector<std::shared_ptr<const RefMap>> full;  // most recent first
std::vector<std::string> want_full;               // asked for, not built yet
std::vector<std::shared_ptr<const Shape>> shape_list;
bool want_shapes = false, shapes_done = false;
std::map<std::string, std::shared_ptr<const Shape>> shape_of; // built along with a full map too

// ------------------------------------------------------------------ small maths

uint16_t to_half(float f)
{
	uint32_t x;
	memcpy(&x, &f, 4);
	uint32_t sign = (x >> 16) & 0x8000;
	int32_t e = (int32_t)((x >> 23) & 0xff) - 127 + 15;
	uint32_t m = x & 0x7fffff;
	if (((x >> 23) & 0xff) == 0xff)
		return (uint16_t)(sign | 0x7c00 | (m ? 0x200 : 0));
	if (e >= 31)
		return (uint16_t)(sign | 0x7c00);
	if (e <= 0) {
		if (e < -10)
			return (uint16_t)sign;
		m |= 0x800000;
		uint32_t shift = (uint32_t)(14 - e);
		uint32_t h = m >> shift;
		if ((m >> (shift - 1)) & 1)
			h++;
		return (uint16_t)(sign | h);
	}
	uint32_t h = sign | ((uint32_t)e << 10) | (m >> 13);
	if (m & 0x1000)
		h++; // round (carries into the exponent correctly)
	return (uint16_t)h;
}

// Separable Gaussian blur of an n x n float image, clamped at the edges.
std::vector<float> blur(const std::vector<float> &src, int n, double sigma)
{
	int rad = (int)std::ceil(3 * sigma);
	std::vector<float> w(2 * rad + 1);
	double ws = 0;
	for (int i = -rad; i <= rad; i++)
		ws += w[i + rad] = (float)std::exp(-0.5 * i * i / (sigma * sigma));
	for (auto &v : w)
		v = (float)(v / ws);
	std::vector<float> tmp(src.size()), out(src.size());
	for (int y = 0; y < n; y++)
		for (int x = 0; x < n; x++) {
			float a = 0;
			for (int i = -rad; i <= rad; i++)
				a += w[i + rad] * src[(size_t)y * n + std::clamp(x + i, 0, n - 1)];
			tmp[(size_t)y * n + x] = a;
		}
	for (int y = 0; y < n; y++)
		for (int x = 0; x < n; x++) {
			float a = 0;
			for (int i = -rad; i <= rad; i++)
				a += w[i + rad] * tmp[(size_t)std::clamp(y + i, 0, n - 1) * n + x];
			out[(size_t)y * n + x] = a;
		}
	return out;
}

std::vector<float> half_size(const std::vector<float> &src, int n)
{
	int m = n / 2;
	std::vector<float> out((size_t)m * m);
	for (int y = 0; y < m; y++)
		for (int x = 0; x < m; x++) {
			size_t i = (size_t)(2 * y) * n + 2 * x;
			out[(size_t)y * m + x] = 0.25f * (src[i] + src[i + 1] + src[i + n] + src[i + n + 1]);
		}
	return out;
}

// (value, d/du, d/dv, extra) as RGBA half; `px` = reference pixels per texel.
std::vector<uint16_t> pack(const std::vector<float> &v, int n, double px, const std::vector<float> *extra)
{
	std::vector<uint16_t> out((size_t)n * n * 4);
	float g = (float)(0.5 / px);
	for (int y = 0; y < n; y++)
		for (int x = 0; x < n; x++) {
			size_t i = (size_t)y * n + x;
			float gu = (v[(size_t)y * n + std::min(x + 1, n - 1)] - v[(size_t)y * n + std::max(x - 1, 0)]) * g;
			float gv = (v[(size_t)std::min(y + 1, n - 1) * n + x] - v[(size_t)std::max(y - 1, 0) * n + x]) * g;
			out[i * 4 + 0] = to_half(v[i]);
			out[i * 4 + 1] = to_half(gu);
			out[i * 4 + 2] = to_half(gv);
			out[i * 4 + 3] = to_half(extra ? (*extra)[i] : 1.0f);
		}
	return out;
}

// ------------------------------------------------------------------ files

std::string dir()
{
	return config_path("maps");
}

std::string icon_path(const std::string &uuid)
{
	return dir() + "/" + uuid + ".png";
}

bool read_file(const std::string &path, std::string &out)
{
	char *s = os_quick_read_utf8_file(path.c_str());
	if (!s)
		return false;
	out = s;
	bfree(s);
	return true;
}

// The catalog's JSON (valorant-api.com's own) into entries; false if it isn't one.
bool parse_catalog(const std::string &json, std::vector<Entry> &out)
{
	Data d = data_json(json);
	if (!d)
		return false;
	obs_data_array_t *a = obs_data_get_array(d.get(), "data");
	if (!a)
		return false;
	out.clear();
	for (size_t i = 0, n = obs_data_array_count(a); i < n; i++) {
		obs_data_t *m = obs_data_array_item(a, i);
		Entry e;
		e.uuid = str(m, "uuid");
		e.name = str(m, "displayName");
		e.icon = str(m, "displayIcon");
		std::string url = str(m, "mapUrl");
		e.key = url.substr(url.find_last_of('/') + 1);
		obs_data_release(m);
		// the uuid becomes a file name: only hex and dashes
		bool safe = !e.uuid.empty() && e.uuid.size() <= 64 &&
			    std::all_of(e.uuid.begin(), e.uuid.end(), [](char c) { return isxdigit((unsigned char)c) || c == '-'; });
		if (safe && !e.key.empty() && e.icon.rfind("https://", 0) == 0)
			out.push_back(e);
	}
	obs_data_array_release(a);
	return !out.empty();
}

void load_saved_catalog()
{
	std::string json;
	std::vector<Entry> list;
	if (!read_file(dir() + "/maps.json", json) || !parse_catalog(json, list))
		return;
	double when = 0;
	std::string t;
	if (read_file(dir() + "/maps.time", t))
		when = atof(t.c_str());
	std::lock_guard<std::mutex> g(mx);
	catalog = list;
	catalog_time = when;
	for (auto &e : catalog)
		have_icon[e.uuid] = file_exists(icon_path(e.uuid));
}

void fetch_catalog()
{
	{
		std::lock_guard<std::mutex> g(mx);
		catalog_tried = now_s();
	}
	HttpResult r = http("GET", CATALOG_URL, {}, "", 20);
	std::vector<Entry> list;
	if (!r.ok() || !parse_catalog(r.body, list)) {
		std::lock_guard<std::mutex> g(mx);
		catalog_error = r.ok() ? "the map list wasn't understood" : (r.error.empty() ? "HTTP " + std::to_string(r.status) : r.error);
		warn("couldn't fetch the map list: %s", catalog_error.c_str());
		return;
	}
	os_mkdirs(dir().c_str());
	double when = (double)time(nullptr);
	os_quick_write_utf8_file((dir() + "/maps.json").c_str(), r.body.c_str(), r.body.size(), false);
	std::string t = std::to_string((long long)when);
	os_quick_write_utf8_file((dir() + "/maps.time").c_str(), t.c_str(), t.size(), false);
	std::lock_guard<std::mutex> g(mx);
	catalog = list;
	catalog_time = when;
	catalog_error.clear();
	for (auto &e : catalog)
		have_icon[e.uuid] = file_exists(icon_path(e.uuid));
	info("map list: %d maps", (int)catalog.size());
}

bool ensure_icon(const Entry &e)
{
	std::string path = icon_path(e.uuid);
	if (file_exists(path))
		return true;
	os_mkdirs(dir().c_str());
	HttpResult r = http_download(e.icon, {}, path, [](int64_t, int64_t) { return !stopping.load(); }, 60);
	bool ok = r.ok() && file_exists(path);
	if (!ok)
		warn("couldn't download the minimap of %s: %s", e.name.c_str(), r.error.empty() ? std::to_string(r.status).c_str() : r.error.c_str());
	std::lock_guard<std::mutex> g(mx);
	have_icon[e.uuid] = ok;
	return ok;
}

// ------------------------------------------------------------------ building

// The picture's alpha (REF_N^2), or empty.
bool decode(const Entry &e, Picture &pic)
{
	if (!ensure_icon(e))
		return false;
	pic = decode_picture(icon_path(e.uuid), &stopping, REF_N);
	if (!pic.ok() || pic.w != REF_N || pic.h != REF_N) {
		warn("the minimap of %s isn't a %dx%d picture", e.name.c_str(), REF_N, REF_N);
		return false;
	}
	return true;
}

std::shared_ptr<Shape> make_shape(const Entry &e, const std::vector<float> &alpha)
{
	auto s = std::make_shared<Shape>();
	s->uuid = e.uuid;
	s->name = e.name;
	std::vector<float> a = alpha;
	int n = REF_N;
	while (n > ACQ_N) {
		a = half_size(a, n);
		n /= 2;
	}
	s->acq = blur(a, ACQ_N, 1.0);
	return s;
}

std::vector<float> alpha_of(const Picture &pic)
{
	const uint8_t *px = pic.frames[0].data();
	std::vector<float> a((size_t)REF_N * REF_N);
	for (size_t i = 0; i < a.size(); i++)
		a[i] = px[i * 4 + 3] / 255.0f;
	return a;
}

std::shared_ptr<RefMap> build_full(const Entry &e)
{
	Picture pic;
	if (!decode(e, pic))
		return nullptr;
	auto r = std::make_shared<RefMap>();
	r->uuid = e.uuid, r->key = e.key, r->name = e.name;
	const int N = REF_N;

	// colour with its mips (premultiplied, so a plain box average)
	r->col.push_back(pic.frames[0]);
	for (int n = N; n > 1; n /= 2) {
		const std::vector<uint8_t> &s = r->col.back();
		int m = n / 2;
		std::vector<uint8_t> d((size_t)m * m * 4);
		for (int y = 0; y < m; y++)
			for (int x = 0; x < m; x++)
				for (int c = 0; c < 4; c++) {
					size_t i = ((size_t)(2 * y) * n + 2 * x) * 4 + c;
					d[((size_t)y * m + x) * 4 + c] =
						(uint8_t)((s[i] + s[i + 4] + s[i + (size_t)n * 4] + s[i + (size_t)n * 4 + 4] + 2) / 4);
				}
		r->col.push_back(std::move(d));
	}

	std::vector<float> alpha = alpha_of(pic);
	// luminance (premultiplied), for the photometric term
	{
		const uint8_t *px = pic.frames[0].data();
		std::vector<float> l((size_t)N * N);
		for (size_t i = 0; i < l.size(); i++)
			l[i] = (0.0722f * px[i * 4] + 0.7152f * px[i * 4 + 1] + 0.2126f * px[i * 4 + 2]) / 255.0f;
		r->lum = pack(blur(l, N, 1.35), N, 1.0, &alpha);
	}
	// the shape at three levels
	std::vector<float> a = half_size(alpha, N); // 512
	r->gn[2] = pack(blur(a, 512, 1.0), 512, 2.0, nullptr);
	a = half_size(a, 512); // 256
	r->gn[1] = pack(blur(a, 256, 1.0), 256, 4.0, nullptr);
	r->acq = blur(a, 256, 1.0);
	a = half_size(a, 256); // 128
	r->gn[0] = pack(blur(a, 128, 1.0), 128, 8.0, nullptr);
	if (stopping)
		return nullptr;
	info("minimap of %s ready", e.name.c_str());
	return r;
}

// ------------------------------------------------------------------ Valorant's log

struct LogReader {
	std::wstring path;
	int64_t pos = -1; // -1: not opened yet
	std::string carry;

	// The last map name in what's new, "" none.
	bool poll(std::string &key)
	{
		HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
				       nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (h == INVALID_HANDLE_VALUE)
			return false;
		LARGE_INTEGER sz;
		bool found = false;
		if (GetFileSizeEx(h, &sz)) {
			int64_t size = sz.QuadPart;
			if (pos < 0)
				pos = std::max<int64_t>(0, size - LOG_FIRST_READ);
			else if (size < pos) // a new log (Valorant started again)
				pos = 0, carry.clear();
			while (pos < size && !stopping) {
				DWORD want = (DWORD)std::min<int64_t>(size - pos, 1 << 20), got = 0;
				std::string buf(want, '\0');
				LARGE_INTEGER at;
				at.QuadPart = pos;
				if (!SetFilePointerEx(h, at, nullptr, FILE_BEGIN) || !ReadFile(h, buf.data(), want, &got, nullptr) ||
				    got == 0)
					break;
				buf.resize(got);
				pos += got;
				std::string text = carry + buf;
				size_t nl = text.find_last_of('\n');
				carry = nl == std::string::npos ? text.substr(text.size() > 4096 ? text.size() - 4096 : 0)
								: text.substr(nl + 1);
				if (nl == std::string::npos)
					continue;
				static const char TAG[] = "LogMapLoadModel: Update: [Map Name: ";
				size_t at2 = std::string::npos, from = 0, end = nl;
				for (size_t f; (f = text.find(TAG, from)) != std::string::npos && f < end; from = f + 1)
					at2 = f;
				if (at2 != std::string::npos) {
					size_t b = at2 + sizeof(TAG) - 1, e = text.find_first_of(" |\r\n", b);
					if (e != std::string::npos && e - b < 64) {
						key = text.substr(b, e - b);
						found = true;
					}
				}
			}
		}
		CloseHandle(h);
		return found;
	}
};

std::wstring log_path()
{
	wchar_t buf[MAX_PATH];
	DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
	if (n == 0 || n >= MAX_PATH)
		return L"";
	return std::wstring(buf) + L"\\VALORANT\\Saved\\Logs\\ShooterGame.log";
}

// ------------------------------------------------------------------ the worker

void set_key(const std::string &key)
{
	std::lock_guard<std::mutex> g(mx);
	std::string uuid;
	for (auto &e : catalog)
		if (e.key == key)
			uuid = e.uuid;
	if (key == cur_key && uuid == cur_uuid)
		return;
	if (key != cur_key)
		info("Valorant's log: map %s%s", key.c_str(), uuid.empty() ? " (no minimap for it)" : "");
	cur_key = key;
	cur_uuid = uuid;
	cur_epoch++;
	if (!uuid.empty() && std::find(want_full.begin(), want_full.end(), uuid) == want_full.end())
		want_full.push_back(uuid); // build it before it's asked for
}

void run()
{
	load_saved_catalog();
	LogReader log;
	log.path = log_path();
	double next_log = 0;
	while (!stopping) {
		// the catalog: missing, old, or the log names a map it doesn't know
		bool fetch;
		{
			std::lock_guard<std::mutex> g(mx);
			double age = (double)time(nullptr) - catalog_time;
			bool unknown = !cur_key.empty() && cur_key != "Init" && cur_uuid.empty();
			double since = now_s() - catalog_tried;
			fetch = (catalog.empty() && since > 60) || (age > CATALOG_MAX_AGE_S && since > CATALOG_RETRY_S) ||
				(unknown && since > CATALOG_RETRY_S);
		}
		if (fetch) {
			fetch_catalog();
			std::string key;
			{
				std::lock_guard<std::mutex> g(mx);
				key = cur_key;
			}
			set_key(key); // looked up again in the new list
		}

		if (now_s() >= next_log && !log.path.empty()) {
			next_log = now_s() + LOG_POLL_S;
			std::string key;
			bool got = log.poll(key);
			if (log.pos >= 0) {
				std::lock_guard<std::mutex> g(mx);
				log_found = true;
			}
			if (got)
				set_key(key);
		}

		// builds asked for
		Entry job;
		bool build = false, shapes_job = false;
		{
			std::lock_guard<std::mutex> g(mx);
			while (!want_full.empty() && !build) {
				std::string u = want_full.front();
				want_full.erase(want_full.begin());
				bool built = std::any_of(full.begin(), full.end(), [&](auto &r) { return r->uuid == u; });
				for (auto &e : catalog)
					if (e.uuid == u && !built)
						job = e, build = true;
			}
			shapes_job = !build && want_shapes && !shapes_done && !catalog.empty();
		}
		if (build) {
			auto r = build_full(job);
			std::lock_guard<std::mutex> g(mx);
			if (r) {
				full.insert(full.begin(), r);
				if (full.size() > KEEP_FULL)
					full.resize(KEEP_FULL);
				auto s = std::make_shared<Shape>();
				s->uuid = r->uuid, s->name = r->name, s->acq = r->acq;
				shape_of[r->uuid] = s;
			}
			continue;
		}
		if (shapes_job) {
			std::vector<Entry> list;
			{
				std::lock_guard<std::mutex> g(mx);
				list = catalog;
			}
			std::vector<std::shared_ptr<const Shape>> out;
			for (auto &e : list) {
				if (stopping)
					break;
				std::shared_ptr<const Shape> s;
				{
					std::lock_guard<std::mutex> g(mx);
					auto it = shape_of.find(e.uuid);
					if (it != shape_of.end())
						s = it->second;
				}
				Picture pic;
				if (!s && decode(e, pic)) {
					auto made = make_shape(e, alpha_of(pic));
					std::lock_guard<std::mutex> g(mx);
					shape_of[e.uuid] = made;
					s = made;
				}
				if (s)
					out.push_back(s);
			}
			std::lock_guard<std::mutex> g(mx);
			shape_list = out;
			shapes_done = !stopping;
			continue;
		}
		std::unique_lock<std::mutex> lk(mx);
		cv.wait_for(lk, std::chrono::milliseconds(250), [] {
			return stopping.load() || !want_full.empty() || (want_shapes && !shapes_done && !catalog.empty());
		});
	}
}

} // namespace

void start()
{
	std::lock_guard<std::mutex> g(mx);
	if (running)
		return;
	stopping = false;
	running = true;
	worker = std::thread(run);
}

void stop()
{
	{
		std::lock_guard<std::mutex> g(mx);
		if (!running)
			return;
		stopping = true;
		running = false;
	}
	cv.notify_all();
	if (worker.joinable())
		worker.join();
}

std::string current(uint64_t *epoch)
{
	std::lock_guard<std::mutex> g(mx);
	if (epoch)
		*epoch = cur_epoch;
	return cur_uuid;
}

std::shared_ptr<const RefMap> get(const std::string &uuid)
{
	if (uuid.empty())
		return nullptr;
	std::lock_guard<std::mutex> g(mx);
	for (size_t i = 0; i < full.size(); i++)
		if (full[i]->uuid == uuid) {
			auto r = full[i];
			if (i > 0) { // most recent first
				full.erase(full.begin() + (long)i);
				full.insert(full.begin(), r);
			}
			return r;
		}
	if (std::find(want_full.begin(), want_full.end(), uuid) == want_full.end()) {
		want_full.push_back(uuid);
		cv.notify_all();
	}
	return nullptr;
}

std::vector<std::shared_ptr<const Shape>> shapes()
{
	std::lock_guard<std::mutex> g(mx);
	if (!want_shapes) {
		want_shapes = true;
		cv.notify_all();
	}
	return shape_list;
}

std::string name_of(const std::string &uuid)
{
	std::lock_guard<std::mutex> g(mx);
	for (auto &e : catalog)
		if (e.uuid == uuid)
			return e.name;
	return "";
}

Status status()
{
	std::lock_guard<std::mutex> g(mx);
	Status s;
	s.log = log_found;
	for (auto &e : catalog)
		if (e.uuid == cur_uuid)
			s.map = e.name;
	s.known = (int)catalog.size();
	for (auto &e : catalog)
		s.ready += have_icon[e.uuid] ? 1 : 0;
	if (catalog.empty())
		s.error = catalog_error;
	return s;
}

} // namespace mapcover::maps
