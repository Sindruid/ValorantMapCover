// Updating Valorant Map Cover from inside OBS: the Update card on the settings page.
//
// It asks sindruid.com for the newest version (soon after OBS starts, then every few hours). When
// the streamer clicks Update, it downloads the installer (a free download, no sign-in), checks its
// SHA-256 against what sindruid.com published, and starts it in update mode. That asks Windows for
// permission. Once the installer has it, OBS closes the normal way (scenes saved). The installer
// waits for OBS to be gone, installs, and opens OBS again, unelevated, with the same command line.
//
// An open settings page carries on by itself: before closing, the plugin leaves a handoff
// (update-handoff.json, the key encrypted for this Windows user) so the next OBS listens on the
// same port with the same key. If the port is taken, the next OBS opens the page again instead.
//
// It never updates while OBS is streaming, recording or running the replay buffer or virtual
// camera, or while another OBS is open. It only updates the installed copy in
// %ProgramData%\obs-studio\plugins\mapcover: a copy installed anywhere else gets a download link.
//
// It also uninstalls Map Cover, from the settings page's "Uninstall" link, with the same uninstaller
// Windows' "Installed apps" runs: that asks Windows for permission, then (if the streamer asked)
// Map Cover's filters come off every source, OBS closes, the uninstaller removes Map Cover (and its
// config folder, if asked), and a small script opens OBS again. Same rules: not while live and so on.
// A copy installed by hand gets told which folder to delete.
#pragma once

#include "server.hpp"

#include <string>

namespace mapcover {

void updater_start();  // module load (UI thread): takes up a handoff, starts checking
void updater_loaded(); // OBS finished loading (UI thread)
// a stream, recording, replay buffer or virtual camera is starting (`starting`), started or stopped (UI thread)
void updater_output_changed(bool starting = false);
void updater_stop(); // OBS is closing, or the module unloads

// GET  /settings/api/self-update[?check=1]   the card's state
// POST /settings/api/self-update?do=install  starts updating; ?do=dismiss forgets an error
// POST /settings/api/self-update?do=uninstall[&scenes=1][&files=1]  starts uninstalling (u_phase)
// POST /settings/api/self-update?do=open_folder  opens the folder of a copy installed by hand
HttpResp updater_api(const HttpReq &r);

// server::start(): the port and key the OBS before an update listened with, once
bool updater_take_handoff(int &port, std::string &key);
void updater_resumed(bool same_port);

} // namespace mapcover
