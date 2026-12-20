// The loopback HTTP server for the settings page (see server.hpp). From OBSPETS's chat-server.cpp.
#include <winsock2.h>
#include <ws2tcpip.h>
using sock_t = SOCKET;
static const sock_t BAD_SOCK = INVALID_SOCKET;
static void close_sock(sock_t s)
{
	closesocket(s);
}

#include "server.hpp"
#include "updater.hpp"
#include "util.hpp"

#include <util/platform.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <random>
#include <thread>

namespace mapcover {

namespace {

std::mutex mu;
std::thread acceptor;
std::atomic<bool> stopping{false};
std::atomic<int> active{0}; // connection threads still running
sock_t listener = BAD_SOCK;
int the_port = 0;
std::string the_key;
bool started = false, ok = false;
const char *SERVER_FILE = "server.json"; // the port and key, for the next OBS
// Where OBS is (server::set_phase): the settings API answers only while it's up, so a page left
// open polls "starting" while OBS loads, not filters that aren't there yet or are going away.
std::atomic<int> phase{(int)server::Phase::Starting};

const size_t MAX_HEAD = 32 * 1024;
const size_t MAX_SETTINGS_BODY = 64 * 1024;
const size_t MAX_IMAGE_BODY = 32 * 1024 * 1024; // POST /settings/api/image: your picture or GIF

// The page's files: only these, from the plugin's data/settings/ and data/update/ (or, while
// developing, from the folder MAPCOVER_PAGES names, so a page edit needs no OBS restart).
struct File {
	const char *dir, *name, *type;
} FILES[] = {
	{"settings", "index.html", "text/html; charset=utf-8"},
	{"settings", "settings.js", "text/javascript; charset=utf-8"},
	{"settings", "settings.css", "text/css; charset=utf-8"},
	{"update", "update.js", "text/javascript; charset=utf-8"},
	{"update", "uninstall.js", "text/javascript; charset=utf-8"},
};

std::string page_file(const std::string &rel)
{
	const char *dev = getenv("MAPCOVER_PAGES");
	if (dev && *dev)
		return std::string(dev) + "/" + rel;
	return module_data_path(rel.c_str());
}

std::string url_decode(const std::string &s)
{
	std::string out;
	for (size_t i = 0; i < s.size(); i++) {
		if (s[i] == '+') {
			out += ' ';
		} else if (s[i] == '%' && i + 2 < s.size() && isxdigit((unsigned char)s[i + 1]) &&
			   isxdigit((unsigned char)s[i + 2])) {
			out += (char)std::stoi(s.substr(i + 1, 2), nullptr, 16);
			i += 2;
		} else {
			out += s[i];
		}
	}
	return out;
}

std::string read_file(const std::string &path)
{
	FILE *f = os_fopen(path.c_str(), "rb");
	if (!f)
		return "";
	std::string out;
	char buf[16384];
	size_t n;
	while ((n = fread(buf, 1, sizeof buf, f)) > 0)
		out.append(buf, n);
	fclose(f);
	return out;
}

const char *reason(int status)
{
	switch (status) {
	case 200:
		return "OK";
	case 302:
		return "Found";
	case 204:
		return "No Content";
	case 400:
		return "Bad Request";
	case 403:
		return "Forbidden";
	case 404:
		return "Not Found";
	case 405:
		return "Method Not Allowed";
	case 413:
		return "Payload Too Large";
	case 409:
		return "Conflict";
	case 415:
		return "Unsupported Media Type";
	case 500:
		return "Internal Server Error";
	case 503:
		return "Service Unavailable";
	default:
		return "Error";
	}
}

// the key, compared in constant time (no early exit on the first wrong letter)
bool key_ok(const std::string &k)
{
	if (the_key.empty() || k.size() != the_key.size())
		return false;
	unsigned char d = 0;
	for (size_t i = 0; i < k.size(); i++)
		d |= (unsigned char)(k[i] ^ the_key[i]);
	return d == 0;
}

// Only a browser that asked for this PC's own address: a page on another site that points its own
// name at 127.0.0.1 (DNS rebinding) sends its own name as the Host, and gets nothing.
bool host_ok(const std::string &host)
{
	std::string p = ":" + std::to_string(the_port);
	return host == "127.0.0.1" + p || host == "localhost" + p;
}

// A browser names the page that sent a POST (Origin). Only our own pages may send one.
bool origin_ok(const std::string &origin)
{
	std::string p = ":" + std::to_string(the_port);
	return origin.empty() || origin == "http://127.0.0.1" + p || origin == "http://localhost" + p;
}

void send_all(sock_t s, const std::string &data)
{
	size_t at = 0;
	while (at < data.size()) {
		int n = send(s, data.data() + at, (int)std::min<size_t>(data.size() - at, 1 << 20), 0);
		if (n <= 0)
			return;
		at += (size_t)n;
	}
}

void respond(sock_t s, const HttpResp &r)
{
	std::string head = "HTTP/1.1 " + std::to_string(r.status) + " " + reason(r.status) + "\r\n";
	head += "Content-Type: " + r.type + "\r\n";
	head += "Content-Length: " + std::to_string(r.body.size()) + "\r\n";
	head += "Cache-Control: no-store\r\n";
	// The pages carry the key in their address: never hand it on (Referer), never let another site
	// show them in a frame (to trick a click), and never let it read what they answer.
	head += "Referrer-Policy: no-referrer\r\nX-Content-Type-Options: nosniff\r\nX-Frame-Options: DENY\r\n";
	head += "Content-Security-Policy: frame-ancestors 'none'\r\nCross-Origin-Resource-Policy: same-origin\r\n";
	if (!r.location.empty())
		head += "Location: " + r.location + "\r\n";
	head += "Connection: close\r\n\r\n";
	send_all(s, head + r.body);
}

HttpResp route(const HttpReq &r)
{
	HttpResp out;
	// The plugin's own links (and an old tab) know only the port: send them on with the key. serve()
	// already rejected any other Host (see host_ok), so a rebinding page can't read the key.
	if (r.method == "GET" && r.path == "/settings/open") {
		std::string sec = r.q("s");
		bool ok = !sec.empty() && sec.size() < 20 &&
			  std::all_of(sec.begin(), sec.end(), [](char c) { return c >= 'a' && c <= 'z'; });
		out.status = 302;
		out.type = "text/plain; charset=utf-8";
		out.location = "/settings/?k=" + the_key + (ok ? "&s=" + sec : "");
		return out;
	}
	// (serve() checked the key of these before it read a body)
	if (r.path == "/settings/api/self-update")
		return updater_api(r);
	if (r.path.rfind("/settings/api/", 0) == 0) {
		auto ph = (server::Phase)phase.load();
		if (ph != server::Phase::Up) {
			out.status = 503;
			out.body = ph == server::Phase::Starting    ? "{\"error\":\"starting\"}"
				   : ph == server::Phase::Switching ? "{\"error\":\"switching\"}"
								    : "{\"error\":\"closing\"}";
			return out;
		}
		return settings_api(r);
	}
	size_t sl = r.path.find('/', 1);
	if (r.method == "GET" && sl != std::string::npos) {
		std::string dir = r.path.substr(1, sl - 1), name = r.path.substr(sl + 1);
		if (name.empty())
			name = "index.html";
		for (auto &f : FILES)
			if (dir == f.dir && name == f.name) {
				std::string body = read_file(page_file(std::string(f.dir) + "/" + f.name));
				if (body.empty())
					break;
				out.type = f.type;
				out.body = std::move(body);
				return out;
			}
	}
	out.status = 404;
	out.type = "text/plain; charset=utf-8";
	out.body = "not found";
	return out;
}

void serve(sock_t s)
{
	DWORD tmo = 5000;
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tmo, sizeof tmo);
	setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&tmo, sizeof tmo);
	std::string buf;
	char chunk[16384];
	size_t head_end = std::string::npos;
	while (head_end == std::string::npos) {
		int n = recv(s, chunk, sizeof chunk, 0);
		if (n <= 0 || stopping)
			return;
		buf.append(chunk, (size_t)n);
		head_end = buf.find("\r\n\r\n");
		if (head_end == std::string::npos && buf.size() > MAX_HEAD)
			return;
	}
	HttpReq r;
	std::string head = buf.substr(0, head_end);
	size_t eol = head.find("\r\n");
	std::string first = head.substr(0, eol);
	size_t sp1 = first.find(' '), sp2 = first.find(' ', sp1 + 1);
	if (sp1 == std::string::npos || sp2 == std::string::npos)
		return;
	r.method = first.substr(0, sp1);
	std::string target = first.substr(sp1 + 1, sp2 - sp1 - 1);
	size_t qm = target.find('?');
	r.path = url_decode(target.substr(0, qm));
	if (qm != std::string::npos)
		for (auto &kv : split(target.substr(qm + 1), '&')) {
			size_t eq = kv.find('=');
			r.query[url_decode(kv.substr(0, eq))] = eq == std::string::npos ? ""
											: url_decode(kv.substr(eq + 1));
		}
	size_t len = 0;
	bool chunked = false;
	std::string origin;
	for (auto &line : split(head.substr(eol == std::string::npos ? head.size() : eol + 2), '\n')) {
		std::string l = lower(line);
		if (l.rfind("content-length:", 0) == 0) {
			std::string v = trim(l.substr(15));
			if (v.empty() || v.size() > 12 || v.find_first_not_of("0123456789") != std::string::npos) {
				respond(s, HttpResp{400, "text/plain", "bad length"});
				return;
			}
			len = (size_t)std::strtoull(v.c_str(), nullptr, 10);
		} else if (l.rfind("transfer-encoding:", 0) == 0) {
			chunked = true;
		} else if (l.rfind("host:", 0) == 0) {
			r.host = trim(l.substr(5));
		} else if (l.rfind("origin:", 0) == 0) {
			origin = trim(l.substr(7));
		}
	}
	// All of this is turned away before a body is read, so no web page can make OBS take in big
	// bodies it would only throw away.
	if (chunked) {
		respond(s, HttpResp{400, "text/plain", "no chunked bodies"});
		return;
	}
	if (!host_ok(r.host) || !origin_ok(origin)) {
		respond(s, HttpResp{403, "text/plain; charset=utf-8", "Open this from 127.0.0.1."});
		return;
	}
	bool settings = r.path.rfind("/settings/api/", 0) == 0;
	if (settings && !key_ok(r.q("k"))) {
		respond(s, HttpResp{403, "application/json; charset=utf-8", "{\"error\":\"key\"}"});
		return;
	}
	if (r.method != "GET" && r.method != "POST") {
		respond(s, HttpResp{405, "text/plain", "method"});
		return;
	}
	size_t most = !settings ? 0 : r.path == "/settings/api/image" ? MAX_IMAGE_BODY : MAX_SETTINGS_BODY;
	if (len > most) {
		respond(s, HttpResp{413, "text/plain", "too big"});
		return;
	}
	r.body = buf.substr(head_end + 4);
	while (r.body.size() < len) {
		int n = recv(s, chunk, sizeof chunk, 0);
		if (n <= 0 || stopping)
			return;
		r.body.append(chunk, (size_t)n);
	}
	r.body.resize(len);
	respond(s, route(r));
}

void accept_loop()
{
	while (!stopping) {
		fd_set rd;
		FD_ZERO(&rd);
		FD_SET(listener, &rd);
		timeval tv{0, 250000};
		int n = select((int)listener + 1, &rd, nullptr, nullptr, &tv);
		if (n <= 0)
			continue;
		sock_t c = accept(listener, nullptr, nullptr);
		if (c == BAD_SOCK)
			continue;
		if (active >= 32) { // (nobody local needs this many at once)
			close_sock(c);
			continue;
		}
		active++;
		std::thread([c] {
			serve(c);
			close_sock(c);
			active--;
		}).detach();
	}
}

} // namespace

namespace server {

bool start()
{
	std::lock_guard<std::mutex> g(mu);
	if (started)
		return ok;
	started = true;
	WSADATA wsa;
	if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
		warn("settings server: no sockets");
		return false;
	}
	// The same port and key as the OBS before, so a settings page left open finds OBS
	// again by itself: from the update handoff (updater.cpp) after an update, else from server.json
	// (the key encrypted for this Windows user with DPAPI). A new key only the first time,
	// or if that file is gone or isn't ours; a new port if another program has taken the old one.
	int want_port = 0;
	std::string want_key;
	bool resumed = updater_take_handoff(want_port, want_key) && want_key.size() == 64;
	if (!resumed) {
		want_port = 0;
		want_key.clear();
		Data d(obs_data_create_from_json_file_safe(config_path(SERVER_FILE).c_str(), "bak"));
		if (!d || !unprotect(str(d.get(), "key"), want_key) || want_key.size() != 64)
			want_key.clear();
		else
			want_port = (int)obs_data_get_int(d.get(), "port");
	}
	if (want_key.size() == 64) {
		the_key = want_key;
	} else {
		std::random_device rd; // (the OS's CSPRNG on MSVC)
		char hex[65];
		for (int i = 0; i < 32; i++)
			snprintf(hex + i * 2, 3, "%02x", (unsigned)(rd() & 0xFF));
		the_key = hex;
	}

	auto listen_on = [](int port) {
		sock_t l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (l == BAD_SOCK)
			return BAD_SOCK;
		sockaddr_in a{};
		a.sin_family = AF_INET;
		a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); // this PC only
		a.sin_port = htons((u_short)port);          // 0: any free port
		if (bind(l, (sockaddr *)&a, sizeof a) != 0 || listen(l, 16) != 0) {
			close_sock(l);
			return BAD_SOCK;
		}
		return l;
	};
	listener = BAD_SOCK;
	if (want_port >= 1024 && want_port <= 65535)
		for (int i = 0; i < 10 && listener == BAD_SOCK; i++) { // (the old OBS may only just have let go)
			if (i)
				std::this_thread::sleep_for(std::chrono::milliseconds(100));
			listener = listen_on(want_port);
		}
	bool same_port = listener != BAD_SOCK;
	if (!same_port)
		listener = listen_on(0);
	sockaddr_in a{};
	socklen_t al = sizeof a;
	if (listener == BAD_SOCK || getsockname(listener, (sockaddr *)&a, &al) != 0) {
		warn("settings server: couldn't listen on 127.0.0.1");
		if (listener != BAD_SOCK)
			close_sock(listener);
		listener = BAD_SOCK;
		return false;
	}
	the_port = ntohs(a.sin_port);
	if (resumed)
		updater_resumed(same_port);
	{ // for the next OBS
		std::string sealed = protect(the_key);
		if (!sealed.empty()) {
			os_mkdirs(config_path("").c_str());
			Data d = data_new();
			obs_data_set_int(d.get(), "port", the_port);
			obs_data_set_string(d.get(), "key", sealed.c_str());
			obs_data_save_json_safe(d.get(), config_path(SERVER_FILE).c_str(), "tmp", "bak");
		}
	}
	stopping = false;
	acceptor = std::thread(accept_loop);
	ok = true;
	info("settings server on 127.0.0.1:%d", the_port);
	return true;
}

void stop()
{
	std::lock_guard<std::mutex> g(mu);
	if (!ok)
		return;
	stopping = true;
	if (acceptor.joinable())
		acceptor.join();
	close_sock(listener);
	listener = BAD_SOCK;
	// connection threads end within their 5 s receive timeout; don't unload under them
	for (int i = 0; i < 60 && active > 0; i++)
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	ok = false;
	started = false;
	WSACleanup();
}

bool is_stopping()
{
	return stopping.load();
}
void start_if_used()
{
	// Once the settings page has been opened on this PC (server.json has its key), the server runs
	// from the start, on the same port with the same key, so a page left open finds OBS again by
	// itself after OBS restarts or updates. While developing the page (MAPCOVER_PAGES: its folder)
	// it always runs. Until then nothing listens.
	const char *dev = getenv("MAPCOVER_PAGES");
	Data d(obs_data_create_from_json_file_safe(config_path(SERVER_FILE).c_str(), "bak"));
	if ((dev && *dev) || (d && !str(d.get(), "key").empty()))
		start();
}
void set_phase(Phase p)
{
	phase = (int)p;
}
int port()
{
	return the_port;
}
const std::string &key()
{
	return the_key;
}
std::string base_url()
{
	return "http://127.0.0.1:" + std::to_string(the_port);
}

} // namespace server

} // namespace mapcover
