// Updating Valorant Map Cover from inside OBS (see updater.hpp). From OBSPETS's updater.cpp,
// without the sign-in: Map Cover is a free download.
#include "updater.hpp"
#include "net.hpp"
#include "cover.hpp"
#include "settings.hpp"
#include "util.hpp"

#include <obs-frontend-api.h>
#include <plugin-support.h>
#include <util/platform.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <random>
#include <thread>
#include <vector>

namespace mapcover {

namespace {

const double FIRST_CHECK_S = 8; // after OBS starts
const double CHECK_EVERY_S = 6 * 3600.0;
const double CHECK_RETRY_S = 10 * 60.0;   // after a check that got no answer (offline, say)
const double STALE_S = 15 * 60;           // a page opening asks again if the last answer is older
const double RETRY_S = 30;                // ... or, when the last check failed, older than this
const double HANDOFF_MAX_AGE_S = 15 * 60; // an update that took longer than this isn't one any more
const double PAGE_RECENT_S = 180;         // a page that asked this recently counts as open
const double PERMISSION_WAIT_S = 10 * 60; // for the Windows prompt to be answered
const char *HANDOFF_FILE = "update-handoff.json";
const char *MAGIC = "MAPCOVER-UPDATE-1"; // the first line of update.txt (tools/installer/mapcover.iss reads it)
const char *UNINSTALL_MAGIC = "MAPCOVER-UNINSTALL-1"; // ... and of uninstall.txt

std::mutex mu;
std::condition_variable cv;
std::thread checker, worker, u_worker;
std::atomic<bool> stopping{false}, started{false};
bool want_check = false;

// what sindruid.com said last
std::string latest, want_sha, page_url = "https://sindruid.com/streamtools/valorant-map-cover";
int64_t want_bytes = 0;
double checked_at = -1e9;
bool answered = false; // the last check got an answer (a failed one is retried sooner)
bool checked = false;  // it answered at least once

// the update in progress: idle, downloading, verifying, permission, closing, error
std::string phase = "idle", error, hint;
double progress = 0;
std::map<std::string, double> seen; // page ("settings") -> when it last asked

// after the restart an update made
struct Handoff {
	bool have = false;
	int port = 0;
	std::string key, from, to;
	std::vector<std::string> pages;
};
Handoff handoff;
std::string updated_from, failed_to;
bool reopen = false;

bool manual = false; // not the installed copy in %ProgramData%: no one-click update or uninstall

// uninstalling, from the settings page: idle, permission, cleaning, closing, error
std::string u_phase = "idle", u_error, u_hint;
std::atomic<bool> ready{false};
std::atomic<bool> streaming{false}, recording{false}, replaying{false}, vcam{false}, starting{false};
std::atomic<void *> main_window{nullptr};

// "0.5.10" > "0.5.9"; anything after a "-" or "+" is ignored
int vcmp(const std::string &a, const std::string &b)
{
	auto parts = [](const std::string &v) {
		std::vector<long> out;
		std::string core = v.substr(0, v.find_first_of("-+"));
		for (auto &p : split(core, '.'))
			out.push_back(std::strtol(p.c_str(), nullptr, 10));
		return out;
	};
	std::vector<long> x = parts(a), y = parts(b);
	for (size_t i = 0; i < std::max(x.size(), y.size()); i++) {
		long p = i < x.size() ? x[i] : 0, q = i < y.size() ? y[i] : 0;
		if (p != q)
			return p < q ? -1 : 1;
	}
	return 0;
}

bool good_version(const std::string &v)
{
	return !v.empty() && v.size() < 24 &&
	       std::all_of(v.begin(), v.end(), [](char c) { return (c >= '0' && c <= '9') || c == '.'; });
}

// sindruid.com, or MAPCOVER_BACKEND while testing (a local test server, say)
std::string backend()
{
	const char *b = getenv("MAPCOVER_BACKEND");
	return b && *b ? b : "https://sindruid.com";
}

bool sleep_unless_stopping(int ms)
{
	std::unique_lock<std::mutex> lk(mu);
	return !cv.wait_for(lk, std::chrono::milliseconds(ms), [] { return stopping.load(); });
}

// ------------------------------------------------------------------ where things are

std::wstring module_dll()
{
	HMODULE h = nullptr;
	wchar_t buf[MAX_PATH * 2];
	if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				(LPCWSTR)&module_dll, &h))
		return L"";
	DWORD n = GetModuleFileNameW(h, buf, (DWORD)(sizeof buf / sizeof buf[0]));
	return n ? std::wstring(buf, n) : L"";
}

std::wstring full_lower(const std::wstring &p)
{
	wchar_t buf[MAX_PATH * 2];
	DWORD n = GetFullPathNameW(p.c_str(), (DWORD)(sizeof buf / sizeof buf[0]), buf, nullptr);
	std::wstring s = n ? std::wstring(buf, n) : p;
	std::replace(s.begin(), s.end(), L'/', L'\\');
	CharLowerBuffW(&s[0], (DWORD)s.size());
	return s;
}

// The installer puts the plugin in %ProgramData%\obs-studio\plugins\mapcover. A copy anywhere else
// (unzipped by hand, a portable OBS) would end up loaded twice, so that one gets a link instead.
// %ProgramData%\obs-studio\plugins\mapcover, where Setup installs it ("" if Windows won't say where
// ProgramData is), or MAPCOVER_SETUP_DIR while testing (a test install, tools/installer/mapcover.iss)
std::wstring setup_dir()
{
	const char *test = getenv("MAPCOVER_SETUP_DIR");
	if (test && *test)
		return widen(test);
	PWSTR pd = nullptr;
	if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramData, 0, nullptr, &pd)))
		return L"";
	std::wstring dir = std::wstring(pd) + L"\\obs-studio\\plugins\\mapcover";
	CoTaskMemFree(pd);
	return dir;
}

// Setup puts the DLL in two places: OBS 33 loads <dir>\mapcover.dll, OBS 32 loads
// <dir>\bin\64bit\mapcover.dll (and OBS 33 skips that copy once it has the other)
bool installed_by_setup()
{
	std::wstring dir = setup_dir(), have = module_dll();
	if (dir.empty() || have.empty())
		return false;
	have = full_lower(have);
	return have == full_lower(dir + L"\\mapcover.dll") || have == full_lower(dir + L"\\bin\\64bit\\mapcover.dll");
}

// The folder this copy of Map Cover is in: what to delete to remove one installed by hand
std::wstring plugin_dir()
{
	std::wstring d = module_dll();
	d = d.substr(0, d.find_last_of(L"\\/"));
	std::wstring low = full_lower(d);
	const std::wstring legacy = L"\\bin\\64bit"; // (the older layout: mapcover\bin\64bit\mapcover.dll)
	if (low.size() > legacy.size() && low.compare(low.size() - legacy.size(), legacy.size(), legacy) == 0)
		d = d.substr(0, d.size() - legacy.size());
	return d;
}

// The plugin's own folder in OBS's config (its pictures and the minimap pictures it downloaded), in
// full: a portable OBS names it from its own folder (..\..\config\...), and the uninstaller isn't there
std::string config_dir()
{
	std::wstring rel = widen(config_path(""));
	wchar_t buf[MAX_PATH * 2];
	DWORD n = GetFullPathNameW(rel.c_str(), (DWORD)(sizeof buf / sizeof buf[0]), buf, nullptr);
	std::string d = narrow(n ? std::wstring(buf, n) : rel);
	std::replace(d.begin(), d.end(), '/', '\\');
	while (!d.empty() && d.back() == '\\')
		d.pop_back();
	return d;
}

std::wstring obs_exe()
{
	wchar_t buf[MAX_PATH * 2];
	DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof buf / sizeof buf[0]));
	return n ? std::wstring(buf, n) : L"";
}

// Whether process `pid` has this plugin's DLL loaded. An OBS that doesn't (a portable OBS, one
// without Map Cover) doesn't hold the file the update replaces, so it doesn't matter. When its
// modules can't be read (it runs as administrator), it counts if it's the same obs64.exe as this one.
bool uses_this_plugin(DWORD pid, const std::wstring &dll, const std::wstring &exe)
{
	HANDLE snap = INVALID_HANDLE_VALUE;
	for (int i = 0; i < 5 && snap == INVALID_HANDLE_VALUE; i++) {
		snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
		if (snap == INVALID_HANDLE_VALUE && GetLastError() != ERROR_BAD_LENGTH)
			break;   // (ERROR_BAD_LENGTH: its modules were changing; try again)
	}
	if (snap != INVALID_HANDLE_VALUE) {
		MODULEENTRY32W me{};
		me.dwSize = sizeof me;
		bool found = false;
		for (BOOL ok = Module32FirstW(snap, &me); ok && !found; ok = Module32NextW(snap, &me))
			found = full_lower(me.szExePath) == dll;
		CloseHandle(snap);
		return found;
	}
	HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (!h)
		return true;   // (can't tell: careful)
	wchar_t buf[MAX_PATH * 2];
	DWORD n = (DWORD)(sizeof buf / sizeof buf[0]);
	bool same = QueryFullProcessImageNameW(h, 0, buf, &n) && full_lower(std::wstring(buf, n)) == exe;
	CloseHandle(h);
	return same;
}

// Another OBS that has Map Cover loaded (a second one, opened with --multi; one in the system tray)
bool another_obs_open()
{
	std::wstring me = obs_exe();
	size_t sl = me.find_last_of(L"\\/");
	std::wstring name = sl == std::wstring::npos ? me : me.substr(sl + 1);
	std::wstring dll = module_dll();
	if (name.empty() || dll.empty())
		return false;
	dll = full_lower(dll);
	me = full_lower(me);
	HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snap == INVALID_HANDLE_VALUE)
		return false;
	PROCESSENTRY32W pe{};
	pe.dwSize = sizeof pe;
	bool found = false;
	DWORD self = GetCurrentProcessId();
	for (BOOL ok = Process32FirstW(snap, &pe); ok && !found; ok = Process32NextW(snap, &pe))
		found = pe.th32ProcessID != self && _wcsicmp(pe.szExeFile, name.c_str()) == 0 &&
			uses_this_plugin(pe.th32ProcessID, dll, me);
	CloseHandle(snap);
	return found;
}

// OBS's own command line, to open it again the same way (portable mode, profile, scene collection,
// ...), without the switches that would start a stream or a recording by themselves.
std::wstring relaunch_args()
{
	int argc = 0;
	LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
	if (!argv)
		return L"";
	static const wchar_t *DROP[] = {L"--startstreaming", L"--startrecording", L"--startreplaybuffer",
					L"--startvirtualcam"};
	std::wstring out;
	for (int i = 1; i < argc; i++) {
		std::wstring a = argv[i];
		bool drop = false;
		for (auto *d : DROP)
			drop = drop || _wcsicmp(a.c_str(), d) == 0;
		if (drop)
			continue;
		if (!out.empty())
			out += L' ';
		if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) {
			out += a;
			continue;
		}
		// quoted the way CommandLineToArgvW reads it back
		out += L'"';
		size_t slashes = 0;
		for (wchar_t c : a) {
			if (c == L'\\') {
				slashes++;
				continue;
			}
			if (c == L'"')
				out.append(slashes * 2 + 1, L'\\');
			else
				out.append(slashes, L'\\');
			slashes = 0;
			out += c;
		}
		out.append(slashes * 2, L'\\');
		out += L'"';
	}
	LocalFree(argv);
	return out;
}

std::wstring work_dir(const wchar_t *name = L"mapcover-update")
{
	wchar_t buf[MAX_PATH + 2];
	DWORD n = GetTempPathW((DWORD)(sizeof buf / sizeof buf[0]), buf);
	std::wstring d = (n ? std::wstring(buf, n) : L"C:\\Windows\\Temp\\") + name + L"\\";
	CreateDirectoryW(d.c_str(), nullptr);
	return d;
}

void clear_dir(const std::wstring &dir)
{
	WIN32_FIND_DATAW fd;
	HANDLE f = FindFirstFileW((dir + L"*").c_str(), &fd);
	if (f == INVALID_HANDLE_VALUE)
		return;
	do {
		if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
			DeleteFileW((dir + fd.cFileName).c_str());
	} while (FindNextFileW(f, &fd));
	FindClose(f);
}

std::string sha256_file(const std::wstring &path, int64_t &size)
{
	size = 0;
	HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
			       FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
	if (f == INVALID_HANDLE_VALUE)
		return "";
	BCRYPT_ALG_HANDLE alg = nullptr;
	BCRYPT_HASH_HANDLE h = nullptr;
	std::string out;
	if (BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0)) &&
	    BCRYPT_SUCCESS(BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0))) {
		std::vector<unsigned char> buf(1 << 16);
		DWORD n = 0;
		bool ok = true;
		while (ok && ReadFile(f, buf.data(), (DWORD)buf.size(), &n, nullptr) && n > 0) {
			ok = BCRYPT_SUCCESS(BCryptHashData(h, buf.data(), n, 0));
			size += n;
		}
		unsigned char dig[32];
		if (ok && BCRYPT_SUCCESS(BCryptFinishHash(h, dig, sizeof dig, 0))) {
			char hex[65];
			for (int i = 0; i < 32; i++)
				snprintf(hex + i * 2, 3, "%02x", dig[i]);
			out = hex;
		}
	}
	if (h)
		BCryptDestroyHash(h);
	if (alg)
		BCryptCloseAlgorithmProvider(alg, 0);
	CloseHandle(f);
	return out;
}

// ------------------------------------------------------------------ asking sindruid.com

void check_now()
{
	HttpResult r = http("GET", backend() + "/streamtools/api/mapcover/update", {}, "", 15);
	Data d = data_json(r.body);
	std::lock_guard<std::mutex> g(mu);
	checked_at = now_s();
	if (r.ok() && d) {
		std::string v = str(d.get(), "version"), s = lower(str(d.get(), "sha256")), pg = str(d.get(), "page");
		latest = good_version(v) ? v : "";
		want_sha = s.size() == 64 && s.find_first_not_of("0123456789abcdef") == std::string::npos ? s : "";
		want_bytes = obs_data_get_int(d.get(), "bytes");
		if (pg.rfind("https://", 0) == 0)
			page_url = pg;
		checked = answered = true;
		if (!latest.empty() && vcmp(latest, PLUGIN_VERSION) > 0)
			info("update: %s is out (this is %s)", latest.c_str(), PLUGIN_VERSION);
	} else if (r.status == 404) {
		latest.clear(); // (none published)
		checked = answered = true;
	} else {
		answered = false;
	}
}

void checker_loop()
{
	double next = now_s() + FIRST_CHECK_S;
	while (!stopping) {
		{
			std::unique_lock<std::mutex> lk(mu);
			cv.wait_for(
				lk,
				std::chrono::milliseconds(std::max<long long>(0, (long long)((next - now_s()) * 1000))),
				[&] { return stopping.load() || want_check || now_s() >= next; });
			if (stopping)
				return;
			want_check = false;
		}
		check_now();
		std::lock_guard<std::mutex> g(mu);
		next = now_s() + (answered ? CHECK_EVERY_S : CHECK_RETRY_S);
	}
}

// ------------------------------------------------------------------ the card's state

// Why OBS can't close for an update (or, `uninstalling`, to remove Map Cover) right now ("": it can)
std::string blocked_reason(bool uninstalling = false)
{
	std::string doing = uninstalling ? "uninstalling" : "updating";
	if (streaming || starting)
		return "You're live. Stop the stream first: " + doing + " closes OBS for a moment.";
	if (recording)
		return "OBS is recording. Stop the recording first: " + doing + " closes OBS for a moment.";
	if (replaying)
		return "The replay buffer is running. Stop it first: " + doing + " closes OBS for a moment.";
	if (vcam)
		return "The virtual camera is on. Stop it first: " + doing + " closes OBS for a moment.";
	if (another_obs_open())
		return "A second OBS with Map Cover is running, maybe hidden in the system tray (by the clock) or only in Task Manager. "
		       "Close that one (right-click its tray icon, then Exit), then try again.";
	return "";
}

bool busy_phase(const std::string &p)
{
	return p == "downloading" || p == "verifying" || p == "permission" || p == "cleaning" || p == "closing";
}

// This OBS's run, made up once: an open page that sees another one reloads (update.js), so it
// always runs this plugin's files and shows this OBS's settings, after a restart or an update.
const std::string &boot_id()
{
	static const std::string id = [] {
		std::random_device rd; // (the OS's CSPRNG on MSVC)
		char b[17];
		snprintf(b, sizeof b, "%08x%08x", (unsigned)rd(), (unsigned)rd());
		return std::string(b);
	}();
	return id;
}

std::string status_json()
{
	std::string blocked = blocked_reason(), u_blocked = blocked_reason(true);
	Data d = data_new();
	std::lock_guard<std::mutex> g(mu);
	obs_data_set_string(d.get(), "current", PLUGIN_VERSION);
	obs_data_set_string(d.get(), "latest", latest.c_str());
	obs_data_set_bool(d.get(), "available", !latest.empty() && vcmp(latest, PLUGIN_VERSION) > 0);
	obs_data_set_bool(d.get(), "checked", checked);
	obs_data_set_int(d.get(), "bytes", want_bytes);
	obs_data_set_string(d.get(), "phase", phase.c_str());
	obs_data_set_double(d.get(), "progress", progress);
	obs_data_set_string(d.get(), "error", error.c_str());
	obs_data_set_string(d.get(), "hint", hint.c_str());
	obs_data_set_string(d.get(), "blocked", blocked.c_str());
	obs_data_set_bool(d.get(), "manual", manual);
	obs_data_set_string(d.get(), "u_phase", u_phase.c_str());
	obs_data_set_string(d.get(), "u_error", u_error.c_str());
	obs_data_set_string(d.get(), "u_hint", u_hint.c_str());
	obs_data_set_string(d.get(), "u_blocked", u_blocked.c_str());
	obs_data_set_string(d.get(), "folder", narrow(manual ? plugin_dir() : setup_dir()).c_str());
	obs_data_set_string(d.get(), "config_folder", config_dir().c_str());
	obs_data_set_string(d.get(), "page_url", page_url.c_str());
	obs_data_set_string(d.get(), "updated_from", updated_from.c_str());
	obs_data_set_string(d.get(), "failed_to", failed_to.c_str());
	obs_data_set_bool(d.get(), "ready", ready.load());
	obs_data_set_string(d.get(), "boot", boot_id().c_str());
	return obs_data_get_json(d.get());
}

HttpResp json(const std::string &body, int status = 200)
{
	HttpResp r;
	r.status = status;
	r.body = body;
	return r;
}

// ------------------------------------------------------------------ updating

void set_phase(const std::string &p, double prog = 0, const std::string &h = "")
{
	std::lock_guard<std::mutex> g(mu);
	phase = p;
	progress = prog;
	hint = h;
}

void fail(const std::string &msg)
{
	warn("update: %s", msg.c_str());
	std::lock_guard<std::mutex> g(mu);
	phase = "error";
	error = msg;
	hint.clear();
	progress = 0;
}

void write_handoff(const std::string &to)
{
	Data d = data_new();
	obs_data_set_int(d.get(), "port", server::port());
	obs_data_set_string(d.get(), "key", protect(server::key()).c_str());
	obs_data_set_string(d.get(), "from", PLUGIN_VERSION);
	obs_data_set_string(d.get(), "to", to.c_str());
	obs_data_set_int(d.get(), "at", (long long)time(nullptr));
	obs_data_array_t *pages = obs_data_array_create();
	{
		std::lock_guard<std::mutex> g(mu);
		for (auto &kv : seen)
			if (now_s() - kv.second < PAGE_RECENT_S) {
				Data it = data_new();
				obs_data_set_string(it.get(), "page", kv.first.c_str());
				obs_data_array_push_back(pages, it.get());
			}
	}
	obs_data_set_array(d.get(), "pages", pages);
	obs_data_array_release(pages);
	std::string path = config_path(HANDOFF_FILE);
	std::string dir = path.substr(0, path.find_last_of("/\\"));
	os_mkdirs(dir.c_str());
	obs_data_save_json_safe(d.get(), path.c_str(), "tmp", "bak");
}

void drop_handoff()
{
	std::string path = config_path(HANDOFF_FILE);
	os_unlink(path.c_str());
	os_unlink((path + ".bak").c_str());
}

// Brings OBS to the front, so the Windows permission prompt the installer brings up isn't left
// blinking in the taskbar behind the browser (UI thread).
void bring_forward(void *)
{
	HWND w = (HWND)main_window.load();
	if (!w)
		return;
	if (IsIconic(w))
		ShowWindow(w, SW_RESTORE);
	HWND fg = GetForegroundWindow();
	DWORD me = GetCurrentThreadId(), them = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
	bool attached = them && them != me && AttachThreadInput(me, them, TRUE);
	BringWindowToTop(w);
	SetForegroundWindow(w);
	if (attached)
		AttachThreadInput(me, them, FALSE);
}

// Starts `exe` (Setup, or the uninstaller) and waits for it to write `ready_file`, which it does once
// Windows gave it permission. Until then nothing has changed. -> its process (close it), or nullptr
// (after `fail_fn`, unless OBS is closing anyway: then the installer carries on once it is gone)
HANDLE start_with_permission(const std::wstring &exe, const std::wstring &params, const std::wstring &dir,
			     const std::wstring &ready_file, const std::wstring &cancel_file, bool uninstalling,
			     const std::function<void(const std::string &)> &fail_fn)
{
	const char *job = uninstalling ? "uninstall" : "update";
	obs_queue_task(OBS_TASK_UI, bring_forward, nullptr, false);
	sleep_unless_stopping(250);
	SHELLEXECUTEINFOW sei{};
	sei.cbSize = sizeof sei;
	sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
	sei.hwnd = (HWND)main_window.load();
	sei.lpVerb = L"open";
	sei.lpFile = exe.c_str();
	sei.lpParameters = params.c_str();
	sei.lpDirectory = dir.c_str();
	sei.nShow = SW_SHOWNORMAL;
	if (!ShellExecuteExW(&sei) || !sei.hProcess) {
		DWORD e = GetLastError();
		if (e == ERROR_CANCELLED)
			fail_fn("Windows didn't get permission, so nothing changed.");
		else
			fail_fn(std::string("Couldn't start the ") + (uninstalling ? "uninstaller" : "installer") +
				" (Windows error " + std::to_string(e) + "). Nothing changed.");
		return nullptr;
	}
	AllowSetForegroundWindow(GetProcessId(sei.hProcess));
	info("%s: %s started, waiting for permission", job, uninstalling ? "uninstaller" : "installer");

	bool have_permission = false;
	for (double t0 = now_s(); !stopping && now_s() - t0 < PERMISSION_WAIT_S;) {
		if (GetFileAttributesW(ready_file.c_str()) != INVALID_FILE_ATTRIBUTES) {
			have_permission = true;
			break;
		}
		if (WaitForSingleObject(sei.hProcess, 150) == WAIT_OBJECT_0) {
			DWORD code = 0;
			GetExitCodeProcess(sei.hProcess, &code);
			CloseHandle(sei.hProcess);
			info("%s: it ended before it had permission (exit code %lu)", job, code);
			fail_fn("Windows didn't get permission, so nothing changed. Try again.");
			return nullptr;
		}
	}
	if (stopping) {
		CloseHandle(sei.hProcess);
		return nullptr;
	}
	const char *off = uninstalling ? "Map Cover wasn't uninstalled" : "The update was called off";
	std::string why = have_permission ? blocked_reason(uninstalling) : ""; // (a stream may have started meanwhile)
	if (!have_permission || !why.empty()) {
		os_quick_write_utf8_file(narrow(cancel_file).c_str(), "x", 1, false);
		CloseHandle(sei.hProcess);
		fail_fn(!have_permission ? std::string("Nobody answered the Windows prompt. ") + off + "; nothing changed."
					 : why + " " + off + "; nothing changed.");
		return nullptr;
	}
	return sei.hProcess;
}

// Closes OBS the normal way (it saves the scenes): again every few seconds, because OBS ignores it
// while one of its own dialogs (Settings) is open. -> false if `proc`, which waits for OBS to be
// gone, gave up first. Closes `proc`.
bool close_obs(HANDLE proc, const std::string &no_window_hint, const std::function<void(const std::string &)> &set_hint)
{
	sleep_unless_stopping(1500); // (the pages see "closing" first)
	double t0 = now_s(), posted = -1e9;
	while (!stopping) {
		HWND w = (HWND)main_window.load();
		if (now_s() - posted > 4) {
			if (w)
				PostMessageW(w, WM_CLOSE, 0, 0);
			posted = now_s();
		}
		if (now_s() - t0 > 6)
			set_hint(w ? "If OBS is showing a window (like Settings), close it so OBS can close." : no_window_hint);
		if (WaitForSingleObject(proc, 200) == WAIT_OBJECT_0) {
			CloseHandle(proc);
			return false;
		}
	}
	CloseHandle(proc);
	return true;
}

void install()
{
	check_now(); // what's newest right now (and its SHA-256)
	std::string ver, sha;
	int64_t bytes;
	{
		std::lock_guard<std::mutex> g(mu);
		ver = latest;
		sha = want_sha;
		bytes = want_bytes;
	}
	if (ver.empty() || vcmp(ver, PLUGIN_VERSION) <= 0)
		return fail("There's no newer version of Map Cover after all.");
	if (sha.empty())
		return fail(
			"sindruid.com didn't say how to check the download, so nothing was installed. Try again later.");

	std::wstring dir = work_dir();
	clear_dir(dir);
	std::wstring exe = dir + L"ValorantMapCover-" + widen(ver) + L"-setup.exe";
	info("update: downloading %s", ver.c_str());
	HttpResult r = http_download(
		backend() + "/streamtools/api/mapcover/update/file", {}, narrow(exe),
		[bytes](int64_t got, int64_t total) {
			if (stopping)
				return false;
			int64_t all = total > 0 ? total : bytes;
			std::lock_guard<std::mutex> g(mu);
			progress = all > 0 ? std::min(1.0, (double)got / (double)all) : 0;
			return true;
		},
		600);
	if (stopping)
		return;
	if (!r.ok()) {
		return fail("Couldn't download the update (" +
			    (r.error.empty() ? "HTTP " + std::to_string(r.status) : r.error) +
			    "). Check the internet connection and try again.");
	}

	set_phase("verifying", 1);
	int64_t size = 0;
	std::string got = sha256_file(exe, size);
	if (got != sha || (bytes > 0 && size != bytes)) {
		DeleteFileW(exe.c_str());
		return fail(
			"The download didn't match what sindruid.com published, so it wasn't installed. Try again.");
	}
	std::string why = blocked_reason();
	if (!why.empty())
		return fail(why);

	// What the installer needs to know (tools/installer/mapcover.iss, UpdateMode): which OBS to wait
	// for, how to open it again, and the file that says it got permission.
	std::wstring ready_file = dir + L"ready", cancel_file = dir + L"cancel", task = dir + L"update.txt";
	std::wstring obs = obs_exe();
	std::wstring obs_dir = obs.substr(0, obs.find_last_of(L"\\/"));
	std::string text = std::string(MAGIC) + "\r\n" + std::to_string(GetCurrentProcessId()) + "\r\n" + narrow(obs) +
			   "\r\n" + narrow(obs_dir) + "\r\n" + narrow(relaunch_args()) + "\r\n" + narrow(ready_file) +
			   "\r\n" + narrow(cancel_file) + "\r\n" + ver + "\r\n";
	if (!os_quick_write_utf8_file(narrow(task).c_str(), text.c_str(), text.size(), true))
		return fail("Couldn't prepare the update (no room in the temp folder?).");

	set_phase("permission");
	std::wstring params = L"/VERYSILENT /SUPPRESSMSGBOXES /NORESTART /SP- \"/LOG=" + dir +
			      L"setup.log\" \"/MAPCOVERUPDATE=" + task + L"\"";
	HANDLE proc = start_with_permission(exe, params, dir, ready_file, cancel_file, false, fail);
	if (!proc)
		return;

	// Close OBS the normal way (it saves the scenes), with the next OBS told where the pages are.
	write_handoff(ver);
	set_phase("closing");
	info("update: closing OBS for the installer");
	bool closed = close_obs(
		proc, "Close OBS yourself (File, then Exit): the update installs once it's closed.",
		[](const std::string &h) {
			std::lock_guard<std::mutex> g(mu);
			hint = h;
		});
	if (!closed) { // the installer gave up waiting for OBS (2 minutes) and installed nothing
		drop_handoff();
		return fail("OBS didn't close, so the update was called off. Nothing changed.");
	}
}

void run_install()
{
	HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
	install();
	if (SUCCEEDED(co))
		CoUninitialize();
}

// ------------------------------------------------------------------ uninstalling

void u_set(const std::string &p, const std::string &h = "")
{
	std::lock_guard<std::mutex> g(mu);
	u_phase = p;
	u_hint = h;
}

void u_fail(const std::string &msg)
{
	warn("uninstall: %s", msg.c_str());
	std::lock_guard<std::mutex> g(mu);
	u_phase = "error";
	u_error = msg;
	u_hint.clear();
}

// OBS's scene collections: obs-studio\basic\scenes, beside plugin_config ("" if it can't tell)
std::string scenes_dir()
{
	std::string conf = config_dir(); // ...\obs-studio\plugin_config\mapcover
	size_t cut = conf.find_last_of('\\');
	cut = cut == std::string::npos || cut == 0 ? std::string::npos : conf.find_last_of('\\', cut - 1);
	return cut == std::string::npos ? "" : conf.substr(0, cut) + "\\basic\\scenes";
}

// Takes the Map Cover filters off every source in the scene collections OBS doesn't have open. (The
// open one is done live, and OBS saves it when it closes.) Each file it changes keeps a .bak.
int strip_other_collections(const std::string &open_name)
{
	std::string dir = scenes_dir();
	std::vector<std::string> files;
	os_dir_t *d = dir.empty() ? nullptr : os_opendir(dir.c_str());
	if (!d)
		return 0;
	while (os_dirent *e = os_readdir(d)) {
		std::string n = e->d_name;
		if (!e->directory && n.size() > 5 && lower(n.substr(n.size() - 5)) == ".json")
			files.push_back(dir + "\\" + n);
	}
	os_closedir(d);
	int total = 0;
	for (auto &path : files) {
		Data c(obs_data_create_from_json_file(path.c_str()));
		if (!c || !obs_data_has_user_value(c.get(), "sources") || str(c.get(), "name") == open_name)
			continue;
		int n = 0;
		for (const char *list : {"sources", "groups"}) {
			obs_data_array_t *arr = obs_data_get_array(c.get(), list);
			for (size_t i = 0; arr && i < obs_data_array_count(arr); i++) {
				Data src(obs_data_array_item(arr, i));
				obs_data_array_t *fl = obs_data_get_array(src.get(), "filters");
				if (!fl)
					continue;
				obs_data_array_t *keep = obs_data_array_create();
				size_t count = obs_data_array_count(fl);
				for (size_t j = 0; j < count; j++) {
					Data f(obs_data_array_item(fl, j));
					if (str(f.get(), "id") == filter_id())
						n++;
					else
						obs_data_array_push_back(keep, f.get());
				}
				if (obs_data_array_count(keep) != count)
					obs_data_set_array(src.get(), "filters", keep);
				obs_data_array_release(keep);
				obs_data_array_release(fl);
			}
			obs_data_array_release(arr);
		}
		if (n && obs_data_save_json_pretty_safe(c.get(), path.c_str(), "tmp", "bak")) {
			info("uninstall: took %d filter(s) off in %s", n, path.c_str());
			total += n;
		}
	}
	return total;
}

// (UI thread) the open scene collection's filters, then saved
void strip_open_collection(void *)
{
	int n = 0;
	for (obs_source_t *f : all_covers()) {
		if (obs_source_t *parent = obs_filter_get_parent(f)) {
			obs_source_filter_remove(parent, f);
			n++;
		}
		obs_source_release(f);
	}
	if (n)
		obs_frontend_save();
	info("uninstall: took %d filter(s) off in the open scene collection", n);
}

// Text for a .cmd file: % doubled; outside quotes, cmd's special characters escaped. `quoted`: the
// text goes between quotes.
std::string cmd_safe(const std::string &s, bool quoted = false)
{
	std::string out;
	for (char c : s) {
		if (c == '"')
			quoted = !quoted;
		if (c == '%')
			out += '%';
		else if (!quoted && strchr("&|<>^()", c))
			out += '^';
		out += c;
	}
	return out;
}

// The uninstaller runs elevated, so it can't open OBS again as this user. This small script, run
// hidden as this user, does: once Map Cover's DLL is gone (removed, so OBS is closed), it opens OBS
// the way it was started. It gives up after about 6 minutes, and deletes itself.
bool start_reopener(const std::wstring &dir)
{
	std::wstring obs = obs_exe(), dll = module_dll();
	if (obs.empty() || dll.empty())
		return false;
	std::wstring obs_dir = obs.substr(0, obs.find_last_of(L"\\/"));
	std::string script = "@echo off\r\n"
			     "chcp 65001 >nul\r\n"
			     "rem Opens OBS again once Valorant Map Cover is uninstalled (from Map Cover's settings page).\r\n"
			     "set /a n=0\r\n"
			     ":wait\r\n"
			     "if not exist \"" + cmd_safe(narrow(dll), true) + "\" goto open\r\n"
			     "set /a n+=1\r\n"
			     "if %n% gtr 360 goto end\r\n"
			     "ping -n 2 127.0.0.1 >nul\r\n"
			     "goto wait\r\n"
			     ":open\r\n"
			     "ping -n 3 127.0.0.1 >nul\r\n"
			     "start \"\" /D \"" + cmd_safe(narrow(obs_dir), true) + "\" \"" + cmd_safe(narrow(obs), true) + "\" " +
			     cmd_safe(narrow(relaunch_args())) + "\r\n"
			     ":end\r\n"
			     "(goto) 2>nul & del \"%~f0\"\r\n";
	std::wstring path = dir + L"reopen-obs.cmd";
	if (!os_quick_write_utf8_file(narrow(path).c_str(), script.c_str(), script.size(), false))
		return false;
	wchar_t sys[MAX_PATH];
	UINT n = GetSystemDirectoryW(sys, MAX_PATH);
	std::wstring cmd = (n ? std::wstring(sys, n) : L"C:\\Windows\\System32") + L"\\cmd.exe";
	std::wstring line = L"cmd.exe /d /c \"\"" + path + L"\"\"";
	STARTUPINFOW si{};
	si.cb = sizeof si;
	PROCESS_INFORMATION pi{};
	if (!CreateProcessW(cmd.c_str(), &line[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP,
			    nullptr, dir.c_str(), &si, &pi))
		return false;
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	return true;
}

// Uninstalls Map Cover with its uninstaller (the one Windows' "Installed apps" runs), in uninstall
// mode (tools/installer/mapcover.iss): it asks Windows for permission, says so, waits for OBS to be
// gone and removes Map Cover. `scenes`: first take its filters off every source; `files`: the
// uninstaller also deletes its config folder (your pictures, the minimap pictures).
void uninstall(bool scenes, bool files)
{
	std::wstring app = setup_dir(), exe = app + L"\\uninstall\\unins000.exe";
	if (app.empty() || GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES)
		return u_fail("Map Cover's uninstaller is missing. Remove it in Windows instead: Settings, Apps, Installed apps, "
			      "Valorant Map Cover (OBS plugin). Or close OBS and delete " + narrow(app) + ".");
	std::wstring dir = work_dir(L"mapcover-uninstall");
	clear_dir(dir);
	// (named for this try: a script from an earlier try may still be waiting)
	std::wstring tag = std::to_wstring(GetTickCount64());
	std::wstring ready_file = dir + L"ready-" + tag, cancel_file = dir + L"cancel-" + tag, task = dir + L"uninstall.txt";
	std::string text = std::string(UNINSTALL_MAGIC) + "\r\n" + std::to_string(GetCurrentProcessId()) + "\r\n" +
			   narrow(ready_file) + "\r\n" + narrow(cancel_file) + "\r\n" + config_dir() + "\r\n" +
			   (files ? "delete" : "keep") + "\r\n";
	if (!os_quick_write_utf8_file(narrow(task).c_str(), text.c_str(), text.size(), true))
		return u_fail("Couldn't prepare the uninstall (no room in the temp folder?).");

	u_set("permission");
	info("uninstall: starting the uninstaller (take off the filters: %s, delete the files: %s)", scenes ? "yes" : "no",
	     files ? "yes" : "no");
	std::wstring params = L"/VERYSILENT /SUPPRESSMSGBOXES /NORESTART \"/LOG=" + dir + L"uninstall.log\" \"/MAPCOVERUNINSTALL=" +
			      task + L"\"";
	HANDLE proc = start_with_permission(exe, params, dir, ready_file, cancel_file, true, u_fail);
	if (!proc)
		return;

	if (scenes) {
		u_set("cleaning");
		char *open = obs_frontend_get_current_scene_collection();
		std::string open_name = open ? open : "";
		bfree(open);
		obs_queue_task(OBS_TASK_UI, strip_open_collection, nullptr, true);
		if (!open_name.empty()) // (without its name, it can't tell which file is the open one)
			strip_other_collections(open_name);
	}
	if (!start_reopener(dir))
		warn("uninstall: couldn't start the script that opens OBS again");

	u_set("closing");
	info("uninstall: closing OBS for the uninstaller");
	bool closed = close_obs(proc, "Close OBS yourself (File, then Exit): Map Cover is removed once it's closed.",
				[](const std::string &h) {
					std::lock_guard<std::mutex> g(mu);
					u_hint = h;
				});
	if (!closed) {
		os_quick_write_utf8_file(narrow(cancel_file).c_str(), "x", 1, false);
		u_fail("OBS didn't close, so Map Cover wasn't uninstalled." +
		       std::string(scenes ? " Its filters are off your sources already." : ""));
	}
}

void run_uninstall(bool scenes, bool files)
{
	HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
	uninstall(scenes, files);
	if (SUCCEEDED(co))
		CoUninitialize();
}

} // namespace

// ------------------------------------------------------------------ the plugin's side

void updater_start()
{
	if (started.exchange(true))
		return;
	stopping = false;
	manual = !installed_by_setup();

	// After an update: the port, key and pages of the OBS before, if it closed for one just now
	std::string path = config_path(HANDOFF_FILE);
	if (file_exists(path)) {
		Data d(obs_data_create_from_json_file_safe(path.c_str(), "bak"));
		drop_handoff();
		long long at = d ? obs_data_get_int(d.get(), "at") : 0;
		std::string key;
		if (d && at > 0 && (double)(time(nullptr) - at) < HANDOFF_MAX_AGE_S &&
		    unprotect(str(d.get(), "key"), key)) {
			std::lock_guard<std::mutex> g(mu);
			handoff.have = true;
			handoff.port = (int)obs_data_get_int(d.get(), "port");
			handoff.key = key;
			handoff.from = str(d.get(), "from");
			handoff.to = str(d.get(), "to");
			obs_data_array_t *pages = obs_data_get_array(d.get(), "pages");
			for (size_t i = 0; pages && i < obs_data_array_count(pages); i++) {
				Data it(obs_data_array_item(pages, i));
				std::string pg = str(it.get(), "page");
				if (pg == "settings")
					handoff.pages.push_back(pg);
			}
			obs_data_array_release(pages);
			if (handoff.to == PLUGIN_VERSION)
				updated_from = handoff.from;
			else
				failed_to = handoff.to;
			info("update: started after updating from %s to %s%s", handoff.from.c_str(), handoff.to.c_str(),
			     handoff.to == PLUGIN_VERSION ? "" : " (it didn't install)");
		}
	}
	bool resume;
	{
		std::lock_guard<std::mutex> g(mu);
		resume = handoff.have;
	}
	if (resume)
		server::start(); // now, on the port the open pages know
	checker = std::thread(checker_loop);
}

void updater_loaded()
{
	main_window = obs_frontend_get_main_window_handle();
	updater_output_changed();
	ready = true;
	std::vector<std::string> pages;
	{
		std::lock_guard<std::mutex> g(mu);
		if (reopen)
			pages = handoff.pages;
		reopen = false;
	}
	// the pages couldn't find this OBS by themselves (the port was taken): open them again
	for (auto &p : pages)
		if (p == "settings")
			open_settings();
}

void updater_output_changed(bool is_starting)
{
	starting = is_starting; // (a stream starting isn't "active" yet)
	streaming = obs_frontend_streaming_active();
	recording = obs_frontend_recording_active();
	replaying = obs_frontend_replay_buffer_active();
	vcam = obs_frontend_virtualcam_active();
}

void updater_stop()
{
	if (!started)
		return;
	{
		std::lock_guard<std::mutex> g(mu);
		stopping = true;
	}
	cv.notify_all();
	if (checker.joinable())
		checker.join();
	if (worker.joinable())
		worker.join();
	if (u_worker.joinable())
		u_worker.join();
	started = false;
}

bool updater_take_handoff(int &port, std::string &key)
{
	std::lock_guard<std::mutex> g(mu);
	if (!handoff.have || handoff.key.empty())
		return false;
	port = handoff.port;
	key = handoff.key;
	handoff.key.clear(); // once
	return true;
}

void updater_resumed(bool same_port)
{
	std::lock_guard<std::mutex> g(mu);
	reopen = !same_port && !handoff.pages.empty();
	info("update: the settings page %s", same_port ? "keep their address" : "open again (the port was taken)");
}

HttpResp updater_api(const HttpReq &r)
{
	{
		std::lock_guard<std::mutex> g(mu);
		seen["settings"] = now_s();
	}
	if (r.method == "GET") {
		if (r.q("check") == "1") {
			std::lock_guard<std::mutex> g(mu);
			if (now_s() - checked_at > (answered ? STALE_S : RETRY_S) && !busy_phase(phase)) {
				want_check = true;
				cv.notify_all();
			}
		}
		return json(status_json());
	}
	if (r.method != "POST")
		return json("{\"error\":\"method\"}", 405);
	std::string what = r.q("do");
	if (what == "dismiss") {
		std::lock_guard<std::mutex> g(mu);
		if (phase == "error") {
			phase = "idle";
			error.clear();
		}
		if (u_phase == "error") {
			u_phase = "idle";
			u_error.clear();
		}
		updated_from.clear();
		failed_to.clear();
		return json("{\"ok\":true}");
	}
	auto refuse = [](const std::string &msg) {
		Data d = data_new();
		obs_data_set_string(d.get(), "error", msg.c_str());
		return json(obs_data_get_json(d.get()), 409);
	};
	if (what == "open_folder") { // (a copy installed by hand: the folder to delete)
		std::wstring dir = plugin_dir();
		if (dir.empty() || (INT_PTR)ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL) <= 32)
			return refuse("Couldn't open the folder.");
		return json("{\"ok\":true}");
	}
	if (what == "uninstall") {
		std::string why = blocked_reason(true);
		if (!why.empty())
			return refuse(why);
		bool scenes = r.q("scenes") == "1", files = r.q("files") == "1";
		std::thread old;
		{
			std::lock_guard<std::mutex> g(mu);
			if (stopping)
				return refuse("OBS is closing.");
			if (busy_phase(u_phase))
				return json("{\"ok\":true}"); // (clicked twice)
			if (busy_phase(phase))
				return refuse("Map Cover is updating. Try again once that's done.");
			if (manual)
				return refuse("This copy of Map Cover was installed by hand. Close OBS and delete its folder instead.");
			u_phase = "permission";
			u_error.clear();
			u_hint.clear();
			old = std::move(u_worker);
		}
		if (old.joinable())
			old.join();
		std::lock_guard<std::mutex> g(mu);
		if (stopping) {
			u_phase = "idle";
			return refuse("OBS is closing.");
		}
		u_worker = std::thread(run_uninstall, scenes, files);
		return json("{\"ok\":true}");
	}
	if (what != "install")
		return json("{\"error\":\"unknown\"}", 404);

	std::string why = blocked_reason();
	if (!why.empty())
		return refuse(why);
	std::thread old;
	{
		std::lock_guard<std::mutex> g(mu);
		if (stopping)
			return refuse("OBS is closing.");
		if (busy_phase(u_phase))
			return refuse("Map Cover is being uninstalled.");
		if (busy_phase(phase))
			return json("{\"ok\":true}"); // (already updating: clicked twice, or from the other page)
		if (manual)
			return refuse(
				"This copy of Map Cover wasn't installed with its installer, so it can't update itself. Download the new version instead.");
		if (latest.empty() || vcmp(latest, PLUGIN_VERSION) <= 0)
			return refuse("There's no newer version of Map Cover.");
		phase = "downloading";
		progress = 0;
		error.clear();
		hint.clear();
		old = std::move(worker);
	}
	if (old.joinable())
		old.join(); // (the last try, finished: it set its phase last)
	std::lock_guard<std::mutex> g(mu);
	if (stopping) { // (OBS began closing meanwhile, and updater_stop() won't wait for a new thread)
		phase = "idle";
		return refuse("OBS is closing.");
	}
	worker = std::thread(run_install);
	return json("{\"ok\":true}");
}

} // namespace mapcover
