// A tiny HTTP server on 127.0.0.1 for the settings page (data/settings/), opened in the default
// browser from OBS's Tools menu or the filter's properties.
//
// Every request with a path under /settings/api/ needs the per-run key the page got in its
// address, so another web page open on this PC can't talk to it. One thread accepts; each
// connection gets a short-lived thread of its own. (From OBSPETS's chat-server, with its own port,
// key and files: both plugins can run in the same OBS.)
#pragma once

#include <map>
#include <string>

namespace mapcover {

struct HttpReq {
	std::string method, path, body;
	std::string host; // the Host header, lower case
	std::map<std::string, std::string> query;
	std::string q(const char *key) const
	{
		auto it = query.find(key);
		return it == query.end() ? std::string() : it->second;
	}
};

struct HttpResp {
	int status = 200;
	std::string type = "application/json; charset=utf-8";
	std::string body;
	std::string location; // a redirect (302)
};

// settings.cpp: every /settings/api/... request with the right key (any thread)
HttpResp settings_api(const HttpReq &r);

namespace server {
bool start(); // once; later calls return whether it runs
void start_if_used(); // module load: start() if the settings page was opened before (or is being developed)
void stop();
// Where OBS is: the settings API answers 503 {"error": "starting"|"switching"|"closing"} unless Up
// (the Update card's /settings/api/self-update always answers)
enum class Phase { Starting, Up, Switching, Closing };
void set_phase(Phase p);
bool is_stopping();
int port();
const std::string &key();
std::string base_url(); // http://127.0.0.1:<port>
} // namespace server

} // namespace mapcover
