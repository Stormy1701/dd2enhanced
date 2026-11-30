// Update check and download from the project's GitHub releases.
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#if __has_include("dd2version.h")
#include "dd2version.h"
#endif

#ifndef DD2_VERSION
#define DD2_VERSION "0.0.0-dev"
#endif
#ifndef DD2_UPDATE_REPO
#define DD2_UPDATE_REPO ""
#endif

struct UpdateInfo {
    bool ok = false;           // the check reached GitHub and understood the answer
    std::string error;         // why not, for the user
    bool newer = false;        // the latest release is newer than this build
    std::string version;       // "0.2.0" (tag without a leading v)
    std::string title;         // release name
    std::string notes;         // release body (Markdown)
    std::string page_url;      // the release's web page
    std::string asset_name;    // the installer (*-setup.exe), empty if the release has none
    std::string asset_url;
    std::string sha256;        // hex digest GitHub publishes for the asset, if any
    uint64_t asset_size = 0;
};

const char* app_version();
std::string update_repo();                                  // "owner/name" (ini [update] repo= or built in)
bool version_newer(const std::string& a, const std::string& b);  // a > b
bool app_is_installed();                                    // run from a copy the installer put there
bool managed_by_recomplauncher();                           // started by RecompLauncher (RECOMPLAUNCHER=1), which updates it
// Blocking: asks GitHub for the latest release of `repo`.
UpdateInfo update_check(const std::string& repo);
// Blocking: downloads the installer to `dest` and checks size and digest.
// `progress(done, total)` returns false to cancel.
bool update_download(const UpdateInfo& u, const std::wstring& dest,
                     const std::function<bool(uint64_t, uint64_t)>& progress, std::string& err);
// Starts the downloaded installer (silent update, it restarts the game when done).
bool update_run_installer(const std::wstring& setup);
