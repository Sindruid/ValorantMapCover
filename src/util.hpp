// Small shared helpers: logging, JSON through obs_data, paths, opening a browser, DPAPI.
#pragma once

#include <obs-module.h>
#include <plugin-support.h>

#include <memory>
#include <string>
#include <vector>

namespace mapcover {

template<typename... A> void info(const char *fmt, A... a)
{
	obs_log(LOG_INFO, fmt, a...);
}
template<typename... A> void warn(const char *fmt, A... a)
{
	obs_log(LOG_WARNING, fmt, a...);
}

double now_s(); // a monotonic clock, seconds

// obs_data with automatic release, for JSON in and out
struct DataDel {
	void operator()(obs_data_t *d) const { obs_data_release(d); }
};
using Data = std::unique_ptr<obs_data_t, DataDel>;
inline Data data_new()
{
	return Data(obs_data_create());
}
inline Data data_json(const std::string &s)
{
	return Data(s.empty() ? nullptr : obs_data_create_from_json(s.c_str()));
}
std::string str(obs_data_t *d, const char *key);
std::string jstr(const std::string &s); // a JSON string literal

struct SourceDel {
	void operator()(obs_source_t *s) const { obs_source_release(s); }
};
using SourceRef = std::unique_ptr<obs_source_t, SourceDel>;

std::string trim(const std::string &s);
std::vector<std::string> split(const std::string &s, char sep);
std::string lower(std::string s);

// where the plugin keeps its own files: %APPDATA%/obs-studio/plugin_config/mapcover/<name>
std::string config_path(const char *name);
std::string module_data_path(const char *name); // the plugin's bundled data/<name>
bool file_exists(const std::string &path);
void open_url(const std::string &url); // in the default browser

std::wstring widen(const std::string &s);
std::string narrow(const std::wstring &w);

// Windows' per-user encryption (DPAPI), as base64: only this Windows user on this PC can read it back.
std::string protect(const std::string &plain);
bool unprotect(const std::string &b64, std::string &plain);

} // namespace mapcover
