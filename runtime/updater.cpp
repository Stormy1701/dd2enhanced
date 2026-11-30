// Update check and download from the project's GitHub releases.
//
// The check reads https://api.github.com/repos/<repo>/releases/latest (only
// when asked: at launcher start if [update] check=1, or "Check now"). Nothing
// is downloaded until the user chooses "Download and install": then the
// release's *-setup.exe asset is fetched over HTTPS, its size and the SHA-256
// digest GitHub lists for it are checked, and it is run as a silent update.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <algorithm>
#include <cctype>
#include <cstring>
#include <cstdio>
#include <memory>
#include <vector>
#include "updater.h"

std::string config_str(const char* key, const char* def);

const char* app_version() { return DD2_VERSION; }

std::string update_repo() { return config_str("update.repo", DD2_UPDATE_REPO); }

namespace {

// ---------------------------------------------------------------- versions
std::vector<long> version_parts(std::string v, std::string& pre) {
    if (!v.empty() && (v[0] == 'v' || v[0] == 'V')) v.erase(0, 1);
    size_t dash = v.find_first_of("-+");
    pre = dash == std::string::npos ? "" : v.substr(dash);
    if (dash != std::string::npos) v.resize(dash);
    std::vector<long> out;
    size_t p = 0;
    while (p <= v.size()) {
        size_t e = v.find('.', p);
        out.push_back(strtol(v.substr(p, e - p).c_str(), nullptr, 10));
        if (e == std::string::npos) break;
        p = e + 1;
    }
    while (out.size() < 3) out.push_back(0);
    return out;
}

// ---------------------------------------------------------------- JSON
// Just enough JSON for the releases API.
struct Json {
    enum Type { NUL, BOOL, NUM, STR, ARR, OBJ } t = NUL;
    bool b = false;
    double n = 0;
    std::string s;
    std::vector<Json> a;
    std::vector<std::pair<std::string, Json>> o;
    const Json& operator[](const char* k) const {
        static const Json none;
        for (auto& kv : o)
            if (kv.first == k) return kv.second;
        return none;
    }
    std::string str() const { return t == STR ? s : std::string(); }
};

struct Parser {
    const char* p;
    const char* end;
    bool fail = false;
    void ws() { while (p < end && isspace((unsigned char)*p)) p++; }
    bool lit(const char* w) {
        size_t n = strlen(w);
        if ((size_t)(end - p) < n || memcmp(p, w, n)) return fail = true, false;
        p += n;
        return true;
    }
    static void utf8(std::string& s, unsigned c) {
        if (c < 0x80) s += (char)c;
        else if (c < 0x800) s += (char)(0xC0 | c >> 6), s += (char)(0x80 | (c & 63));
        else if (c < 0x10000) s += (char)(0xE0 | c >> 12), s += (char)(0x80 | (c >> 6 & 63)), s += (char)(0x80 | (c & 63));
        else s += (char)(0xF0 | c >> 18), s += (char)(0x80 | (c >> 12 & 63)), s += (char)(0x80 | (c >> 6 & 63)), s += (char)(0x80 | (c & 63));
    }
    unsigned hex4() {
        unsigned v = 0;
        for (int i = 0; i < 4; i++) {
            if (p >= end) { fail = true; return 0; }
            char c = *p++;
            v = v * 16 + (isdigit((unsigned char)c) ? c - '0' : (tolower(c) - 'a' + 10) & 15);
        }
        return v;
    }
    std::string string() {
        std::string s;
        p++;  // "
        while (p < end && *p != '"') {
            char c = *p++;
            if (c != '\\') { s += c; continue; }
            if (p >= end) break;
            c = *p++;
            switch (c) {
            case 'n': s += '\n'; break;
            case 't': s += '\t'; break;
            case 'r': s += '\r'; break;
            case 'b': s += '\b'; break;
            case 'f': s += '\f'; break;
            case 'u': {
                unsigned u = hex4();
                if (u >= 0xD800 && u < 0xDC00 && end - p >= 6 && p[0] == '\\' && p[1] == 'u') {
                    p += 2;
                    unsigned lo = hex4();
                    u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                }
                utf8(s, u);
                break;
            }
            default: s += c;
            }
        }
        if (p >= end) fail = true;
        else p++;
        return s;
    }
    Json value(int depth = 0) {
        Json j;
        ws();
        if (p >= end || depth > 64) { fail = true; return j; }
        char c = *p;
        if (c == '{') {
            j.t = Json::OBJ;
            p++;
            ws();
            if (p < end && *p == '}') { p++; return j; }
            while (!fail) {
                ws();
                if (p >= end || *p != '"') { fail = true; break; }
                std::string k = string();
                ws();
                if (p >= end || *p != ':') { fail = true; break; }
                p++;
                j.o.emplace_back(std::move(k), value(depth + 1));
                ws();
                if (p < end && *p == ',') { p++; continue; }
                if (p < end && *p == '}') { p++; break; }
                fail = true;
            }
        } else if (c == '[') {
            j.t = Json::ARR;
            p++;
            ws();
            if (p < end && *p == ']') { p++; return j; }
            while (!fail) {
                j.a.push_back(value(depth + 1));
                ws();
                if (p < end && *p == ',') { p++; continue; }
                if (p < end && *p == ']') { p++; break; }
                fail = true;
            }
        } else if (c == '"') {
            j.t = Json::STR;
            j.s = string();
        } else if (c == 't') {
            j.t = Json::BOOL, j.b = true, lit("true");
        } else if (c == 'f') {
            j.t = Json::BOOL, lit("false");
        } else if (c == 'n') {
            lit("null");
        } else {
            char* e = nullptr;
            j.t = Json::NUM;
            j.n = strtod(p, &e);
            if (e == p) fail = true;
            p = e;
        }
        return j;
    }
};

// ---------------------------------------------------------------- HTTP
std::wstring widen(const std::string& s) {
    std::wstring w(MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), (int)w.size());
    return w;
}

struct Handle {
    HINTERNET h = nullptr;
    ~Handle() { if (h) WinHttpCloseHandle(h); }
};

std::string win_error(const char* what, DWORD e) {
    char msg[256] = {};
    if (e >= 12000 && e < 13000) {
        if (e == ERROR_WINHTTP_NAME_NOT_RESOLVED || e == ERROR_WINHTTP_CANNOT_CONNECT)
            return "Could not reach GitHub. Check the internet connection.";
        if (e == ERROR_WINHTTP_TIMEOUT) return "GitHub did not answer in time. Try again later.";
        if (e == ERROR_WINHTTP_SECURE_FAILURE) return "The secure connection to GitHub could not be made.";
        FormatMessageA(FORMAT_MESSAGE_FROM_HMODULE | FORMAT_MESSAGE_IGNORE_INSERTS, GetModuleHandleA("winhttp.dll"), e,
                       0, msg, sizeof msg, nullptr);
    } else {
        FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, e, 0, msg, sizeof msg, nullptr);
    }
    std::string m = msg;
    while (!m.empty() && (m.back() == '\n' || m.back() == '\r' || m.back() == ' ')) m.pop_back();
    char buf[400];
    snprintf(buf, sizeof buf, "%s failed (%lu%s%s).", what, (unsigned long)e, m.empty() ? "" : ": ", m.c_str());
    return buf;
}

// GET over HTTPS (redirects followed). `sink` receives the body in pieces and
// returns false to stop. Returns the HTTP status, 0 on a connection error.
int https_get(const std::string& url, const wchar_t* accept, uint64_t& length,
              const std::function<bool(const char*, size_t)>& sink, std::string& err) {
    std::wstring w = widen(url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof uc;
    wchar_t host[256] = {}, path[2048] = {};
    uc.lpszHostName = host, uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path, uc.dwUrlPathLength = 2048;
    wchar_t extra[2048] = {};
    uc.lpszExtraInfo = extra, uc.dwExtraInfoLength = 2048;
    if (!WinHttpCrackUrl(w.c_str(), 0, 0, &uc) || uc.nScheme != INTERNET_SCHEME_HTTPS) {
        err = "Bad update address: " + url;
        return 0;
    }
    std::wstring ua = L"DD2Recomp-Updater/" + widen(DD2_VERSION);
    Handle s, c, r;
    s.h = WinHttpOpen(ua.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s.h)  // before Windows 8.1
        s.h = WinHttpOpen(ua.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s.h) { err = win_error("Starting WinHTTP", GetLastError()); return 0; }
    DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
#ifdef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
    protocols |= WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
#endif
    if (!WinHttpSetOption(s.h, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof protocols)) {
        protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
        WinHttpSetOption(s.h, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof protocols);
    }
    WinHttpSetTimeouts(s.h, 10000, 10000, 15000, 30000);
    c.h = WinHttpConnect(s.h, host, uc.nPort, 0);
    if (!c.h) { err = win_error("Connecting", GetLastError()); return 0; }
    std::wstring object = std::wstring(path) + extra;
    r.h = WinHttpOpenRequest(c.h, L"GET", object.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                             WINHTTP_FLAG_SECURE);
    if (!r.h) { err = win_error("Opening the request", GetLastError()); return 0; }
    // only https -> https redirects
    DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    WinHttpSetOption(r.h, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof policy);
    std::wstring headers = std::wstring(L"Accept: ") + accept + L"\r\nX-GitHub-Api-Version: 2022-11-28\r\n";
    if (!WinHttpSendRequest(r.h, headers.c_str(), (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(r.h, nullptr)) {
        err = win_error("Contacting GitHub", GetLastError());
        return 0;
    }
    DWORD status = 0, sz = sizeof status;
    WinHttpQueryHeaders(r.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                        &status, &sz, WINHTTP_NO_HEADER_INDEX);
    wchar_t lenbuf[32] = {};
    sz = sizeof lenbuf;
    length = 0;
    if (WinHttpQueryHeaders(r.h, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, lenbuf, &sz,
                            WINHTTP_NO_HEADER_INDEX))
        length = _wcstoui64(lenbuf, nullptr, 10);
    std::vector<char> buf(1 << 16);
    for (;;) {
        DWORD got = 0;
        if (!WinHttpReadData(r.h, buf.data(), (DWORD)buf.size(), &got)) {
            err = win_error("Downloading", GetLastError());
            return 0;
        }
        if (!got) break;
        if (!sink(buf.data(), got)) { err = "Cancelled."; return 0; }
    }
    return (int)status;
}

bool repo_ok(const std::string& r) {
    size_t slash = r.find('/');
    if (slash == std::string::npos || slash == 0 || slash + 1 >= r.size() || r.find('/', slash + 1) != std::string::npos)
        return false;
    for (char c : r)
        if (!isalnum((unsigned char)c) && c != '-' && c != '_' && c != '.' && c != '/') return false;
    return true;
}

bool ends_with_ci(const std::string& s, const char* suf) {
    size_t n = strlen(suf);
    if (s.size() < n) return false;
    for (size_t i = 0; i < n; i++)
        if (tolower((unsigned char)s[s.size() - n + i]) != tolower((unsigned char)suf[i])) return false;
    return true;
}

// SHA-256 with CNG.
struct Sha256 {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    Sha256() {
        if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0)
            BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0);
    }
    ~Sha256() {
        if (h) BCryptDestroyHash(h);
        if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    }
    void add(const void* d, size_t n) { if (h) BCryptHashData(h, (PUCHAR)d, (ULONG)n, 0); }
    std::string hex() {
        unsigned char out[32] = {};
        if (!h || BCryptFinishHash(h, out, 32, 0)) return "";
        char s[65];
        for (int i = 0; i < 32; i++) snprintf(s + 2 * i, 3, "%02x", out[i]);
        return s;
    }
};

}  // namespace

bool version_newer(const std::string& a, const std::string& b) {
    std::string pa, pb;
    std::vector<long> va = version_parts(a, pa), vb = version_parts(b, pb);
    size_t n = std::max(va.size(), vb.size());
    va.resize(n), vb.resize(n);
    for (size_t i = 0; i < n; i++)
        if (va[i] != vb[i]) return va[i] > vb[i];
    // same numbers: a release beats a pre-release / dev build of it
    if (pa.empty() != pb.empty()) return pa.empty();
    return false;
}

bool managed_by_recomplauncher() {
    const char* e = getenv("RECOMPLAUNCHER");
    return e && strcmp(e, "1") == 0;
}

bool app_is_installed() {
    wchar_t buf[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (!n || n >= MAX_PATH) return false;
    std::wstring dir(buf);
    dir.resize(dir.find_last_of(L"\\/") + 1);
    return GetFileAttributesW((dir + L"unins000.exe").c_str()) != INVALID_FILE_ATTRIBUTES;
}

UpdateInfo update_check(const std::string& repo) {
    UpdateInfo u;
    if (!repo_ok(repo)) {
        u.error = repo.empty() ? "No update source is set for this build." : "The update source \"" + repo + "\" is not a GitHub repository name.";
        return u;
    }
    std::string body, err;
    uint64_t len = 0;
    int status = https_get("https://api.github.com/repos/" + repo + "/releases/latest", L"application/vnd.github+json",
                           len, [&](const char* d, size_t n) { body.append(d, n); return body.size() < (8u << 20); }, err);
    if (status == 0) { u.error = err; return u; }
    if (status == 404) { u.error = "No releases have been published yet."; return u; }
    if (status == 403 || status == 429) { u.error = "GitHub is limiting requests right now. Try again in a while."; return u; }
    if (status != 200) { u.error = "GitHub answered with status " + std::to_string(status) + "."; return u; }
    Parser p{body.data(), body.data() + body.size()};
    Json j = p.value();
    if (p.fail || j.t != Json::OBJ) { u.error = "GitHub's answer could not be read."; return u; }
    std::string tag = j["tag_name"].str();
    if (tag.empty()) { u.error = "The latest release has no version tag."; return u; }
    u.version = (tag[0] == 'v' || tag[0] == 'V') ? tag.substr(1) : tag;
    u.title = j["name"].str();
    u.notes = j["body"].str();
    u.page_url = j["html_url"].str();
    for (const Json& a : j["assets"].a) {
        std::string name = a["name"].str();
        if (!ends_with_ci(name, "-setup.exe")) continue;
        std::string url = a["browser_download_url"].str();
        if (url.rfind("https://github.com/", 0) != 0) continue;  // only from the release itself
        u.asset_name = name;
        u.asset_url = url;
        u.asset_size = (uint64_t)a["size"].n;
        std::string dg = a["digest"].str();
        if (dg.rfind("sha256:", 0) == 0) u.sha256 = dg.substr(7);
        break;
    }
    u.newer = version_newer(u.version, DD2_VERSION);
    u.ok = true;
    return u;
}

bool update_download(const UpdateInfo& u, const std::wstring& dest,
                     const std::function<bool(uint64_t, uint64_t)>& progress, std::string& err) {
    if (u.asset_url.empty()) { err = "This release has no installer to download."; return false; }
    std::wstring part = dest + L".part";
    FILE* f = _wfopen(part.c_str(), L"wb");
    if (!f) { err = "Could not write to the temporary folder."; return false; }
    Sha256 sha;
    uint64_t done = 0, total = u.asset_size;
    bool write_ok = true;
    int status = https_get(u.asset_url, L"application/octet-stream", total,
                           [&](const char* d, size_t n) {
                               if (fwrite(d, 1, n, f) != n) { write_ok = false; return false; }
                               sha.add(d, n);
                               done += n;
                               return progress(done, total ? total : u.asset_size);
                           }, err);
    fclose(f);
    if (!write_ok) err = "The disk is full or the temporary folder cannot be written.";
    if (status != 200 || !write_ok) {
        if (status && status != 200) err = "The download failed (status " + std::to_string(status) + ").";
        DeleteFileW(part.c_str());
        return false;
    }
    if (u.asset_size && done != u.asset_size) {
        err = "The download is incomplete. Try again.";
        DeleteFileW(part.c_str());
        return false;
    }
    if (!u.sha256.empty()) {
        std::string got = sha.hex(), want = u.sha256;
        for (char& c : want) c = (char)tolower((unsigned char)c);
        if (got != want) {
            err = "The downloaded installer does not match the release's checksum, so it was deleted. Try again.";
            DeleteFileW(part.c_str());
            return false;
        }
    }
    DeleteFileW(dest.c_str());
    if (!MoveFileW(part.c_str(), dest.c_str())) {
        err = "Could not finish the download in the temporary folder.";
        DeleteFileW(part.c_str());
        return false;
    }
    return true;
}

bool update_run_installer(const std::wstring& setup) {
    // /SILENT: progress window only; the installer closes nothing (the game
    // has already exited) and starts the game again when it is done.
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof sei;
    sei.fMask = SEE_MASK_NOASYNC;
    sei.lpVerb = L"open";
    sei.lpFile = setup.c_str();
    sei.lpParameters = L"/SILENT /SUPPRESSMSGBOXES /NORESTART /SP-";
    sei.nShow = SW_SHOWNORMAL;
    return ShellExecuteExW(&sei) != FALSE;
}
