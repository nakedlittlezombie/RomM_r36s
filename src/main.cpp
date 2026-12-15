// RomM Downloader for R36S / dArkOS
//
// Browses a RomM server, shows platform + rom grids with cover art and
// downloads roms into the device's roms folder (/roms or /roms2).
//
// Build: see tools/build.sh.  Runs on the R36S (640x480, gamepad) and on
// the desktop (SDL dummy video driver + keyboard) for development.

#include <SDL2/SDL.h>
#include <SDL2/SDL_ttf.h>
#include <SDL2/SDL_image.h>

#include <curl/curl.h>

#include <cctype>
#include <cmath>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <algorithm>
#include <map>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include <chrono>
#include <ctime>

#include "json.hpp"
#include "zip.hpp"

// ---------------------------------------------------------------- utils ---

#define TRACE(...) do { if (getenv("ROMM_DEBUG")) { fprintf(stderr, __VA_ARGS__); fflush(stderr); } } while (0)

static std::string g_exe_dir = ".";

static std::string exe_dir() {
    if (g_exe_dir == ".") {
        char buf[4096];
        ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
        if (n > 0) { buf[n] = 0; g_exe_dir = std::filesystem::path(buf).parent_path().string(); }
        else g_exe_dir = ".";
    }
    return g_exe_dir;
}

static std::string join(const std::string& a, const std::string& b) {
    if (a.empty()) return b;
    bool aslash = a.back() == '/';
    bool bslash = !b.empty() && b.front() == '/';
    if (aslash && bslash) return a + b.substr(1);
    if (aslash || bslash) return a + b;
    return a + "/" + b;
}

static bool file_exists(const std::string& p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0;
}

static bool dir_exists(const std::string& p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

static bool mkdirs(const std::string& p) {
    std::error_code ec;
    std::filesystem::create_directories(p, ec);
    return dir_exists(p);
}

static std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

static std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out; std::string cur;
    for (char c : s) { if (c == sep) { out.push_back(cur); cur.clear(); } else cur += c; }
    out.push_back(cur);
    return out;
}

static std::string human_size(long long n) {
    char buf[64];
    if (n >= 1024LL * 1024 * 1024) snprintf(buf, sizeof buf, "%.1f GB", n / 1073741824.0);
    else if (n >= 1024 * 1024) snprintf(buf, sizeof buf, "%.1f MB", n / 1048576.0);
    else if (n >= 1024) snprintf(buf, sizeof buf, "%.0f KB", n / 1024.0);
    else snprintf(buf, sizeof buf, "%lld B", n);
    return buf;
}

static std::string lower(std::string s) { for (auto& c : s) c = tolower((unsigned char)c); return s; }

// ---------------------------------------------------------------- config ---

struct Config {
    std::string server;                 // set in Settings (no test values shipped)
    std::string token;                  // set in Settings
    std::string username;               // user auth: when set (with password) a JWT
    std::string password;               // is fetched from the server instead of `token`
    int card = 1;                       // 1 = /roms, 2 = /roms2
    int theme = 0;                      // 0 = dark, 1 = light
    std::string base1 = "/roms";
    std::string base2 = "/roms2";

    std::string path() const { return join(exe_dir(), "romm.cfg"); }

    void load() {
        std::ifstream f(path());
        std::string line;
        while (std::getline(f, line)) {
            line = trim(line);
            if (line.empty() || line[0] == '#') continue;
            auto p = split(line, '=');
            if (p.size() < 2) continue;
            std::string k = trim(p[0]);
            std::string v = trim(line.substr(line.find('=') + 1));
            if (k == "server") server = v;
            else if (k == "token") token = v;
            else if (k == "username") username = v;
            else if (k == "password") password = v;
            else if (k == "card") card = atoi(v.c_str());
            else if (k == "theme") theme = atoi(v.c_str());
            else if (k == "base1") base1 = v;
            else if (k == "base2") base2 = v;
        }
        if (getenv("ROMM_SERVER")) server = getenv("ROMM_SERVER");
        while (server.size() > 1 && server.back() == '/') server.pop_back();
        if (getenv("ROMM_TOKEN"))  token  = getenv("ROMM_TOKEN");
        if (getenv("ROMM_USERNAME")) username = getenv("ROMM_USERNAME");
        if (getenv("ROMM_PASSWORD")) password = getenv("ROMM_PASSWORD");
        if (getenv("ROMM_BASE1"))  base1  = getenv("ROMM_BASE1");
        if (getenv("ROMM_BASE2"))  base2  = getenv("ROMM_BASE2");
    }
    void save() const {
        std::ofstream f(path());
        f << "server=" << server << "\n"
          << "token=" << token << "\n"
          << "username=" << username << "\n"
          << "password=" << password << "\n"
          << "card=" << card << "\n"
          << "theme=" << theme << "\n"
          << "base1=" << base1 << "\n"
          << "base2=" << base2 << "\n";
    }
    std::string base() const { return card == 2 ? base2 : base1; }
};

// ---------------------------------------------------------------- models ---

struct Platform {
    long id = 0;
    std::string slug, fs_slug, name;
    long rom_count = 0;
};

struct Rom {
    long id = 0;
    long platform_id = 0;
    std::string name, fs_name, fs_path, platform_fs_slug;
    long long size = 0;
    std::string cover_small_path;   // server-relative /assets/... path
    std::string cover_large_path;   // server-relative large cover (gamelist art)
    std::string url_cover;          // external fallback
    std::string screenshot_path;    // server-relative screenshot (gamelist <image>)
    std::string summary;            // game description (for the detail panel)
    std::string genre, developer, publisher;   // from metadatum, if present
    long long first_release_ms = 0;            // epoch millis, if present
    long player_count = 0;
    bool on_server = true;
};

// ---------------------------------------------------------------- helpers ---

// strip a "?..." query (RomM asset paths carry ?ts=...)
static std::string strip_query(std::string s) {
    auto q = s.find('?');
    if (q != std::string::npos) s = s.substr(0, q);
    return s;
}

// escape text for XML character data
static std::string xml_escape(const std::string& s) {
    std::string o; o.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '&': o += "&amp;"; break;
            case '<': o += "&lt;";  break;
            case '>': o += "&gt;";  break;
            case '"': o += "&quot;"; break;
            default:  o += c;
        }
    }
    return o;
}

// Remove trailing region/language/version tag groups from a file stem:
// "Chrono Trigger (USA) (En,Fr)" -> "Chrono Trigger"  (the display name
// convention used by the existing gamelist.xml collection).
static std::string strip_trailing_tags(std::string s) {
    std::string orig = s;
    for (int pass = 0; pass < 8 && !s.empty(); pass++) {
        while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
        if (s.empty()) break;
        char o = s.back() == ')' ? '(' : (s.back() == ']' ? '[' : 0);
        if (!o) break;
        size_t p = s.rfind(o);
        if (p == std::string::npos || p == 0) break;
        std::string tag = s.substr(p + 1, s.size() - p - 2);
        if (tag.size() > 36) break;
        bool ok = !tag.empty();
        for (char c : tag)
            if (!(isalnum((unsigned char)c) || std::strchr(" ,.+-!#&'/", c))) { ok = false; break; }
        if (!ok) break;
        s = s.substr(0, p);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
    return s.empty() ? orig : s;
}

// Pull a region tag out of a rom filename: "Chrono Trigger (USA) (En,Fr)"
// -> "USA". Scans parenthesised groups, splits on commas, returns the first
// token matching a known region. Empty string when none found.
static std::string region_of(const std::string& name) {
    static const char* known[] = {
        "USA", "Europe", "Japan", "World", "Australia", "Germany", "France",
        "Spain", "Italy", "Sweden", "Netherlands", "Korea", "Asia", "Canada",
        "Brazil", "China", "Demo", "Beta", "Unl", "Proto",
    };
    size_t i = 0;
    while ((i = name.find('(', i)) != std::string::npos) {
        size_t j = name.find(')', i);
        if (j == std::string::npos) break;
        std::string group = name.substr(i + 1, j - i - 1);
        i = j + 1;
        for (const auto& tok : split(group, ',')) {
            std::string t = trim(tok);
            for (const char* k : known)
                if (t == k) return t;
        }
    }
    return "";
}

// epoch millis -> EmulationStation <releasedate> format (YYYYMMDDT000000)
static std::string fmt_releasedate(long long ms) {
    if (ms <= 0) return "";
    time_t t = (time_t)(ms / 1000);
    struct tm tmv;
    gmtime_r(&t, &tmv);
    char buf[24];
    snprintf(buf, sizeof buf, "%04d%02d%02dT000000",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
    return buf;
}

// ------------------------------------------------------------- romm api ---

class RommClient {
public:
    std::string server;
    std::string token;       // static API token (Authorization: Bearer)
    std::string username;    // user auth: when set (with password), a JWT is
    std::string password;    // fetched via POST /api/token and used instead
    std::string auth_err;    // last login failure reason, for display
    std::atomic<bool> online{false};   // last GET reached the server (any HTTP status)

    RommClient() { curl_global_init(CURL_GLOBAL_DEFAULT); }
    ~RommClient() { curl_global_cleanup(); }

    static size_t discard(void*, size_t sz, size_t n, void*) { return sz * n; }

    // Resolve the bearer token for requests: user JWT when username/password
    // are configured (lazy login, refreshed when expired), else the API token.
    std::string bearer() {
        std::lock_guard<std::mutex> g(auth_mu);
        if (username.empty() && password.empty()) return token;
        if (jwt.empty() || (long long)time(nullptr) >= jwt_exp) {
            std::string lerr;
            if (!login_locked(lerr)) {
                auth_err = lerr;
                TRACE("login failed: %s\n", lerr.c_str());
                return token;   // fall back to the static token if set
            }
            auth_err.clear();
        }
        return jwt;
    }

    // Drop the cached JWT so the next request logs in again.
    void invalidate_auth() { std::lock_guard<std::mutex> g(auth_mu); jwt.clear(); jwt_exp = 0; }

    static std::string urlenc(const std::string& s) {
        static const char* hex = "0123456789ABCDEF";
        std::string o;
        for (unsigned char c : s) {
            if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') o += (char)c;
            else if (c == ' ') o += '+';
            else { o += '%'; o += hex[c >> 4]; o += hex[c & 15]; }
        }
        return o;
    }

    // GET a url, returns body (empty string on transport error).
    // Retries once after re-login when the server rejects the JWT (401).
    bool get(const std::string& url, std::string& out, std::string* err = nullptr,
             long timeout_s = 15) {
        std::string body;
        long http = 0;
        for (int attempt = 0; attempt < 2; attempt++) {
            body.clear();
            http = 0;
            CURL* c = curl_easy_init();
            if (!c) { if (err) *err = "curl init"; return false; }
            std::string btok = bearer();
            curl_easy_setopt(c, CURLOPT_URL, url.c_str());
            curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, +[](void* p, size_t s, size_t n, void* u) -> size_t {
                static_cast<std::string*>(u)->append((const char*)p, s * n);
                return s * n;
            });
            curl_easy_setopt(c, CURLOPT_WRITEDATA, &body);
            curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
            curl_easy_setopt(c, CURLOPT_TIMEOUT, timeout_s);
            curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
            curl_easy_setopt(c, CURLOPT_USERAGENT, "RomMDownloader/1.0");
            struct curl_slist* hdr = nullptr;
            if (!btok.empty()) {
                std::string h = "Authorization: Bearer " + btok;
                hdr = curl_slist_append(hdr, h.c_str());
            }
            curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
            CURLcode rc = curl_easy_perform(c);
            curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http);
            online = (rc == CURLE_OK);
            TRACE("get %s -> rc=%d http=%ld body=%zu\n", url.c_str(), (int)rc, http, body.size());
            curl_slist_free_all(hdr);
            curl_easy_cleanup(c);
            if (rc != CURLE_OK) {
                if (err) *err = curl_easy_strerror(rc);
                return false;
            }
            if (http == 401 && !username.empty() && attempt == 0) { invalidate_auth(); continue; }
            break;
        }
        if (http >= 400) {
            if (err) {
                *err = "HTTP " + std::to_string(http);
                if (!auth_err.empty()) *err += " (" + auth_err + ")";
                // include the server's error message when present
                size_t q = body.find("\"detail\"");
                if (q != std::string::npos) {
                    size_t c1 = body.find('"', q + 8);
                    size_t c2 = c1 == std::string::npos ? std::string::npos : body.find('"', c1 + 1);
                    if (c1 != std::string::npos && c2 != std::string::npos && c2 > c1)
                        *err += ": " + body.substr(c1 + 1, c2 - c1 - 1);
                }
            }
            // still return body so caller can inspect error json
        }
        out = std::move(body);
        return http < 400;
    }

private:
    std::string jwt;
    long long jwt_exp = 0;
    std::mutex auth_mu;

    // Exchange username/password for a JWT (OAuth2 password grant).
    // Older RomM builds serve POST /api/token, newer ones /api/auth/token,
    // so both paths are tried. No cookies are sent, which also skips the
    // server's CSRF check. Must be called with auth_mu held.
    bool login_locked(std::string& err) {
        const char* paths[] = { "/api/token", "/api/auth/token" };
        for (const char* path : paths) {
            // RomM 5.x bakes only the *requested* scopes into the JWT; a
            // password-grant login without them yields a token that
            // authenticates but matches zero of the user's scopes, so every
            // scoped route answers 403 "Forbidden". Ask for exactly the read
            // scopes this client uses; older servers ignore the field.
            std::string form = "grant_type=password&username=" + urlenc(username)
                             + "&password=" + urlenc(password)
                             + "&scope=platforms.read+roms.read";
            std::string body;
            long http = 0;
            CURL* c = curl_easy_init();
            if (!c) { err = "curl init"; return false; }
            curl_easy_setopt(c, CURLOPT_URL, (server + path).c_str());
            curl_easy_setopt(c, CURLOPT_POST, 1L);
            curl_easy_setopt(c, CURLOPT_POSTFIELDS, form.c_str());
            curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)form.size());
            curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, +[](void* p, size_t s, size_t n, void* u) -> size_t {
                static_cast<std::string*>(u)->append((const char*)p, s * n);
                return s * n;
            });
            curl_easy_setopt(c, CURLOPT_WRITEDATA, &body);
            curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
            curl_easy_setopt(c, CURLOPT_TIMEOUT, 20L);
            curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
            curl_easy_setopt(c, CURLOPT_USERAGENT, "RomMDownloader/1.0");
            struct curl_slist* hdr = curl_slist_append(nullptr, "Content-Type: application/x-www-form-urlencoded");
            curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
            CURLcode rc = curl_easy_perform(c);
            curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http);
            curl_slist_free_all(hdr);
            curl_easy_cleanup(c);
            // body deliberately not logged on the success path: it carries
            // the JWT, and ROMM_DEBUG logs land on the handheld's disk.
            TRACE("login %s -> rc=%d http=%ld\n", path, (int)rc, http);
            if (rc != CURLE_OK) { err = curl_easy_strerror(rc); return false; }
            if (http == 404) continue;   // endpoint moved; try the next path
            if (http >= 400) {
                err = "login HTTP " + std::to_string(http);
                size_t q = body.find("\"detail\"");
                if (q != std::string::npos) {
                    size_t c1 = body.find('"', q + 8);
                    size_t c2 = c1 == std::string::npos ? std::string::npos : body.find('"', c1 + 1);
                    if (c1 != std::string::npos && c2 != std::string::npos && c2 > c1)
                        err += ": " + body.substr(c1 + 1, c2 - c1 - 1);
                }
                return false;
            }
            try {
                mj::Value v = mj::parse(body);
                const mj::Value* at = v.find("access_token");
                if (!at || at->type != mj::Type::String || at->str.empty()) {
                    err = "login: no access_token in response";
                    return false;
                }
                jwt = at->str;
                long long expires = (long long)v.get_num("expires", 3600.0);
                if (expires < 60) expires = 3600;
                jwt_exp = (long long)time(nullptr) + expires - 30;
                TRACE("login ok, jwt exp in %llds\n", jwt_exp - (long long)time(nullptr));
                return true;
            } catch (const std::exception& e) {
                err = std::string("login: bad json: ") + e.what();
                return false;
            }
        }
        err = "login: no token endpoint on server";
        return false;
    }

public:

    // Download url to a temp file, reporting progress. Returns http status.
    // Retries once after re-login when the server rejects the JWT (401).
    long download_to(const std::string& url, const std::string& dest,
                     std::atomic<long long>* done, std::atomic<long long>* total,
                     std::string* err = nullptr, long timeout_s = 0,
                     std::atomic<bool>* cancel = nullptr) {
        for (int attempt = 0; attempt < 2; attempt++) {
            CURL* c = curl_easy_init();
            FILE* f = fopen(dest.c_str(), "wb");
            if (!c || !f) { if (err) *err = "init"; if (f) fclose(f); if (c) curl_easy_cleanup(c); return -1; }
            curl_easy_setopt(c, CURLOPT_URL, url.c_str());
            curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, +[](void* p, size_t s, size_t n, void* u) -> size_t {
                fwrite(p, 1, s * n, (FILE*)u);
                return s * n;
            });
            curl_easy_setopt(c, CURLOPT_WRITEDATA, f);
            curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
            if (timeout_s) curl_easy_setopt(c, CURLOPT_TIMEOUT, timeout_s);
            curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
            curl_easy_setopt(c, CURLOPT_USERAGENT, "RomMDownloader/1.0");
            curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
            struct ProgCtx { std::atomic<long long>* done; std::atomic<long long>* total; std::atomic<bool>* cancel; } pctx{done, total, cancel};
            curl_easy_setopt(c, CURLOPT_XFERINFODATA, &pctx);
            curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION,
                +[](void* clientp, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t) -> int {
                    auto* pc = static_cast<ProgCtx*>(clientp);
                    if (pc->done) pc->done->store((long long)dlnow);
                    if (pc->total && dltotal > 0) pc->total->store((long long)dltotal);
                    if (pc->cancel && pc->cancel->load()) return 1;  // select pressed: abort transfer
                    return 0;
                });
            std::string btok = bearer();
            struct curl_slist* hdr = curl_slist_append(nullptr, ("Authorization: Bearer " + btok).c_str());
            curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
            CURLcode rc = curl_easy_perform(c);
            long http = 0;
            curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http);
            if (total) {
                curl_off_t t = 0;
                curl_easy_getinfo(c, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &t);
                if (t > 0) total->store((long long)t);
            }
            fclose(f);
            curl_slist_free_all(hdr);
            curl_easy_cleanup(c);
            if (rc != CURLE_OK) { if (err) *err = curl_easy_strerror(rc); return -1; }
            if (http == 401 && !username.empty() && attempt == 0) { invalidate_auth(); continue; }
            return http;
        }
        return -1;
    }

    bool fetch_platforms(std::vector<Platform>& out, std::string& err) {
        std::string body;
        if (!get(join(server, "/api/platforms"), body, &err)) return false;
        try {
            mj::Value v = mj::parse(body);
            out.clear();
            for (const auto& pv : v.arr) {
                Platform p;
                p.id = pv.get_i64("id");
                p.slug = pv.get_str("slug");
                p.fs_slug = pv.get_str("fs_slug", p.slug);
                p.name = pv.get_str("display_name", pv.get_str("name", p.slug));
                p.rom_count = pv.get_i64("rom_count");
                if (p.id) out.push_back(p);
            }
            std::sort(out.begin(), out.end(), [](const Platform& a, const Platform& b) {
                return lower(a.name) < lower(b.name);
            });
            return true;
        } catch (const std::exception& e) { err = e.what(); return false; }
    }

    // rom-list load progress, shown by the loading overlay
    std::atomic<long> prog_cur{0}, prog_tot{0};

    bool fetch_roms(long platform_id, std::vector<Rom>& out, std::string& err) {
        out.clear();
        prog_cur = 0; prog_tot = 0;
        const long page = 200;   // server caps limit somewhere >=200 (500 returns junk)
        // large collections: deep-offset pages are slow on the server (10-16s
        // each), so fetch the remaining pages in parallel — the server handles
        // concurrent queries fine and this cuts a 3000-rom platform from ~65s
        // to under ~10s.
        auto make_url = [&](long off, bool with_total) {
            std::ostringstream u;
            u << server << "/api/roms?platform_ids=" << platform_id
              << "&limit=" << page << "&offset=" << off
              << "&order_by=name_sort_key&order_dir=asc"
              << (with_total ? "&with_total=true" : "");
            return u.str();
        };
        auto parse_items = [&](const std::string& body, std::vector<Rom>& dst, long& total,
                               std::string& e) -> bool {
            mj::Value v;
            try { v = mj::parse(body); } catch (const std::exception& ex) { e = ex.what(); return false; }
            total = (long)v.get_i64("total", 0);
            const mj::Array* items = v.get_arr("items");
            if (!items) return true;
            for (const auto& rv : *items) {
                Rom r;
                r.id = rv.get_i64("id");
                r.platform_id = platform_id;
                r.name = rv.get_str("name", rv.get_str("fs_name", "?"));
                r.fs_name = rv.get_str("fs_name");
                r.fs_path = rv.get_str("fs_path");
                r.platform_fs_slug = rv.get_str("platform_fs_slug");
                r.size = rv.get_i64("fs_size_bytes");
                r.cover_small_path = strip_query(rv.get_str("path_cover_small"));
                r.cover_large_path = strip_query(rv.get_str("path_cover_large"));
                r.summary = rv.get_str("summary");
                r.url_cover = rv.get_str("url_cover");
                // screenshot for the gamelist <image> tag: prefer the first
                // merged screenshot, else the single screenshot_path field
                if (const mj::Array* shots = rv.get_arr("merged_screenshots")) {
                    if (!shots->empty() && shots->front().type == mj::Type::String)
                        r.screenshot_path = strip_query(shots->front().str);
                }
                if (r.screenshot_path.empty())
                    r.screenshot_path = strip_query(rv.get_str("screenshot_path"));
                if (const mj::Value* m = rv.find("metadatum")) {
                    if (const mj::Array* g = m->get_arr("genres"))
                        if (!g->empty() && g->front().type == mj::Type::String) r.genre = g->front().str;
                    if (const mj::Array* d = m->get_arr("developers"))
                        if (!d->empty() && d->front().type == mj::Type::String) r.developer = d->front().str;
                    if (const mj::Array* pb = m->get_arr("publishers"))
                        if (!pb->empty() && pb->front().type == mj::Type::String) r.publisher = pb->front().str;
                    r.first_release_ms = (long long)m->get_num("first_release_date");
                    r.player_count = (long)m->get_num("player_count");
                }
                r.on_server = rv.get_bool("has_file_on_disk", true);
                if (r.id) dst.push_back(r);
            }
            return true;
        };
        // first page (with_total tells us how many pages remain)
        std::string body;
        long total = 0;
        if (!get(make_url(0, true), body, &err, 90)) return false;
        std::vector<Rom> roms;
        if (!parse_items(body, roms, total, err)) return false;
        prog_tot = total;
        prog_cur = (long)roms.size();
        if (total <= (long)roms.size() || roms.empty()) {
            out = std::move(roms);
            std::sort(out.begin(), out.end(), [](const Rom& a, const Rom& b) {
                return lower(a.name) < lower(b.name);
            });
            return true;
        }
        // remaining pages, 4 workers pulling offsets from a shared counter
        const int nw = 4;
        std::atomic<long> next_off{page};
        std::vector<std::vector<Rom>> parts(nw);
        std::atomic<bool> failed{false};
        std::string first_err;
        std::mutex err_mu;
        std::vector<std::thread> workers;
        for (int wi = 0; wi < nw; wi++) {
            workers.emplace_back([&, wi]() {
                std::vector<Rom>& local = parts[wi];
                for (;;) {
                    long off = next_off.fetch_add(page);
                    if (off >= total || failed.load()) break;
                    std::string b, e2;
                    if (!get(make_url(off, false), b, &e2, 90)) {
                        std::lock_guard<std::mutex> g(err_mu);
                        if (!failed.exchange(true)) first_err = e2;
                        break;
                    }
                    size_t before = local.size();
                    long t2 = 0;
                    if (!parse_items(b, local, t2, e2)) {
                        std::lock_guard<std::mutex> g(err_mu);
                        if (!failed.exchange(true)) first_err = e2;
                        break;
                    }
                    prog_cur.fetch_add((long)(local.size() - before));
                }
            });
        }
        for (auto& t : workers) t.join();
        if (failed.load()) { err = first_err.empty() ? "page fetch failed" : first_err; return false; }
        for (auto& p : parts) roms.insert(roms.end(), p.begin(), p.end());
        prog_cur = (long)roms.size();
        std::sort(roms.begin(), roms.end(), [](const Rom& a, const Rom& b) {
            return lower(a.name) < lower(b.name);
        });
        out = std::move(roms);
        return true;
    }
};

// ---------------------------------------------------- platform logo names ---

// Maps RomM slugs onto the bundled logo PNG names (from the ES "logos" set).
static const std::map<std::string, std::string> LOGO_ALIAS = {
    {"dc", "dreamcast"}, {"neo-geo-pocket", "ngp"}, {"neo-geo-pocket-color", "ngpc"},
    {"psp-minis", "pspminis"}, {"new-nintendo-3ds", "n64"}, {"sega-cd", "segacd"},
    {"sega-32x", "sega32x"}, {"sega-genesis", "genesis"}, {"sega-mega-drive", "genesis"},
    {"sega-saturn", "saturn"}, {"sega-game-gear", "gamegear"}, {"sega-master-system", "mastersystem"},
    {"pc-engine", "pcengine"}, {"pc-engine-cd", "pcenginecd"}, {"pc-fx", "pcfx"},
    {"nintendo-entertainment-system", "nes"}, {"super-nintendo", "snes"},
    {"nintendo-64", "n64"}, {"nintendo-ds", "nds"}, {"nintendo-gamecube", "gc"},
    {"nintendo-3ds", "n64"}, {"playstation", "psx"}, {"playstation-2", "psp"},
    {"turbo-grafx-16", "tg16"}, {"turbo-grafx-16-cd", "tg-cd"},
    {"game-boy", "gb"}, {"game-boy-advance", "gba"}, {"game-boy-color", "gbc"},
    {"super-grafx", "supergrafx"}, {"amiga-cd32", "amigacd32"},
    {"amstrad-cpc", "amstradcpc"}, {"atari-8-bit", "atari800"},
    {"commodore-64", "c64"}, {"commodore-128", "c128"}, {"commodore-16", "c16"},
    {"commodore-plus4", "c16"}, {"microsoft-msx", "msx"}, {"apple-ii", "apple2"},
    {"apple-iigs", "apple2"}, {"sufami-turbo", "snes"}, {"satellaview", "satellaview"},
};

static std::string norm_slug(const std::string& s) {
    std::string o;
    for (char c : s) if (isalnum((unsigned char)c)) o += (char)tolower((unsigned char)c);
    return o;
}

static std::string logo_name_for(const std::string& slug) {
    if (slug.empty()) return "";
    auto it = LOGO_ALIAS.find(lower(slug));
    if (it != LOGO_ALIAS.end()) return it->second;
    return norm_slug(slug);
}

// --------------------------------------------------------- es_systems map ---

// Parses an EmulationStation es_systems.cfg to map system name/theme -> path,
// so downloaded roms land in the folder ES actually scans.
static void parse_es_systems(const std::string& cfgpath,
                             std::map<std::string, std::string>& out) {
    std::ifstream f(cfgpath);
    if (!f) return;
    std::string line;
    std::string name, theme, path;
    while (std::getline(f, line)) {
        auto tagval = [&](const char* t) -> std::string {
            std::string o = "<" + std::string(t) + ">";
            std::string c = "</" + std::string(t) + ">";
            size_t a = line.find(o); if (a == std::string::npos) return "";
            size_t b = line.find(c, a);
            if (b == std::string::npos) return "";
            return trim(line.substr(a + o.size(), b - a - o.size()));
        };
        if (line.find("<system>") != std::string::npos) { name = theme = path = ""; }
        std::string v;
        if (!(v = tagval("name")).empty()) name = v;
        if (!(v = tagval("theme")).empty()) theme = v;
        if (!(v = tagval("path")).empty()) path = v;
        if (line.find("</system>") != std::string::npos && !path.empty()) {
            if (!name.empty()) out[lower(name)] = path;
            if (!theme.empty()) out[lower(theme)] = path;
        }
    }
}

static std::map<std::string, std::string> load_es_map() {
    std::map<std::string, std::string> m;
    const char* cands[] = {
        "/etc/emulationstation/es_systems.cfg",
        "/roms/es_systems.cfg",
        "/userdata/system/configs/emulationstation/es_systems.cfg",
    };
    for (const char* c : cands) parse_es_systems(c, m);
    return m;
}

// ------------------------------------------------------------------ app ---

enum class Screen { Platforms, Roms, Settings, Keyboard, Error };

struct DLState {
    std::atomic<bool> active{false};
    std::atomic<bool> cancel{false};
    std::atomic<long long> done{0};
    std::atomic<long long> total{0};
    std::atomic<int> phase{0};        // 0 idle, 1 downloading, 2 extracting, 3 done, 4 error
    std::string rom_name;
    std::string dest_path;
    std::string error;
    long rom_id = 0;
};

struct App {
    Config cfg;
    RommClient api;
    Screen screen = Screen::Platforms;
    Screen prev_screen = Screen::Platforms;

    std::vector<Platform> platforms;
    std::vector<Rom> roms;            // filtered rom list of current platform
    std::vector<Rom> all_roms;        // unfiltered
    int plat_sel = 0;
    int rom_sel = 0;
    long rom_page = 0;
    bool hide_downloaded = false;
    std::string search_term;

    std::string status_line;
    std::string error_msg;
    Uint32 toast_until = 0;             // status_line shown as a toast until this tick

    // cover cache: server path -> surface (owned), keyed by rom id string
    std::map<std::string, SDL_Surface*> covers;
    std::mutex cover_mu;
    std::atomic<bool> covers_dirty{false};
    std::atomic<bool> cover_fetching{false};
    std::vector<Rom> cover_q;      // pending cover fetches (drained by worker)
    std::mutex cover_q_mu;

    // settings
    int settings_sel = 0;
    std::string kb_field;             // which config field the keyboard edits
    std::string kb_value;

    DLState dl;
    std::thread dl_thread;

    // ---- async rom loading ----------------------------------------------
    std::thread load_thread;
    std::atomic<bool> loading{false};
    std::atomic<bool> load_cancel{false};
    long pending_plat_id = -1;          // platform to load once the current load finishes
    std::atomic<bool> load_finished{false};
    std::atomic<bool> load_error{false};
    std::string load_error_msg;
    std::mutex load_mu;
    long loading_platform_id = 0;
    std::string loading_platform_name;
    std::vector<Rom> loaded_roms;
    std::map<long, std::vector<Rom>> rom_cache;   // platform_id -> roms

    // ---- platform logo cache ---------------------------------------------
    std::map<std::string, SDL_Surface*> logos;
    SDL_Surface* get_logo(const std::string& slug) {
        std::string cand = logo_name_for(slug);
        if (cand.empty()) return nullptr;
        auto it = logos.find(cand);
        if (it != logos.end()) return it->second;
        std::string path = join(exe_dir(), "logos") + "/" + cand + ".png";
        SDL_Surface* s = file_exists(path) ? IMG_Load(path.c_str()) : nullptr;
        logos.emplace(cand, s);
        return s;
    }

    std::map<std::string, std::string> es_map;

    SDL_Window* win = nullptr;
    SDL_Renderer* ren = nullptr;
    TTF_Font *f_brand = nullptr, *f_h1 = nullptr, *f_row = nullptr,
             *f_lbl = nullptr, *f_body = nullptr, *f_mono = nullptr;
    int W = 640, H = 480;

    // ---- destinations -------------------------------------------------
    std::string dest_dir(const Rom& r) const {
        // prefer the ES path for this platform, remapped to the selected card
        std::string slug = !r.platform_fs_slug.empty() ? r.platform_fs_slug : r.fs_path;
        auto it = es_map.find(lower(slug));
        std::string base;
        if (it != es_map.end()) {
            std::string p = it->second;
            // normalise trailing slash, remap /roms -> /roms2 etc
            while (p.size() > 1 && p.back() == '/') p.pop_back();
            size_t slash = p.find_last_of('/');
            std::string root = slash != std::string::npos ? p.substr(0, slash) : p;
            std::string leaf = slash != std::string::npos ? p.substr(slash + 1) : "";
            if (root == cfg.base1 || root == "/Roms" || root == "/roms") root = cfg.base1;
            else if (root == cfg.base2 || root == "/roms2") root = cfg.base2;
            base = leaf.empty() ? root : join(root, leaf);
        } else {
            base = join(cfg.base(), slug);
        }
        return base;
    }

    std::string dest_file(const Rom& r) const { return join(dest_dir(r), r.fs_name); }

    bool is_downloaded(const Rom& r) const { return file_exists(dest_file(r)); }

    void refresh_platforms() {
        std::string err;
        status_line = "Loading platforms...";
        if (!api.fetch_platforms(platforms, err)) {
            status_line = "";
            error_msg = "Could not load platforms:\n" + err;
            screen = Screen::Error;
            return;
        }
        // keep only platforms with roms
        platforms.erase(std::remove_if(platforms.begin(), platforms.end(),
            [](const Platform& p) { return p.rom_count <= 0; }), platforms.end());
        status_line = std::to_string(platforms.size()) + " platforms";
        TRACE("refresh_platforms: %d platforms, status='%s'\n", (int)platforms.size(), status_line.c_str());
        plat_sel = std::min(plat_sel, (int)platforms.size() - 1);
        if (plat_sel < 0) plat_sel = 0;
        // test hook: ROMM_TEST_OPEN=<platform slug> jumps straight into it
        if (const char* to = getenv("ROMM_TEST_OPEN")) {
            for (size_t i = 0; i < platforms.size(); i++) {
                const Platform& p = platforms[i];
                if ((!p.slug.empty() && strcmp(p.slug.c_str(), to) == 0) ||
                    (!p.fs_slug.empty() && strcmp(p.fs_slug.c_str(), to) == 0)) {
                    plat_sel = (int)i;
                    screen = Screen::Roms;
                    refresh_roms();
                    break;
                }
            }
        }
    }

    void refresh_roms() {
        if (platforms.empty()) return;
        const Platform& p = platforms[plat_sel];
        // reuse a previous load for this platform if we have it
        auto cit = rom_cache.find(p.id);
        if (cit != rom_cache.end() && !cit->second.empty()) {
            all_roms = cit->second;
            apply_filter();
            rom_sel = 0; rom_page = 0;
            return;
        }
        if (loading.load()) {
            if (loading_platform_id == p.id) return;   // same platform: let it finish
            pending_plat_id = p.id;                    // different: start after it completes
            return;
        }
        if (load_thread.joinable()) load_thread.join();
        loading = true; load_cancel = false; load_finished = false; load_error = false;
        load_error_msg.clear();
        loading_platform_id = p.id; loading_platform_name = p.name;
        all_roms.clear();
        apply_filter();          // don't show the previous platform's list while loading
        status_line = "Loading " + p.name + "...";
        load_thread = std::thread([this, p]() {
            std::string err;
            std::vector<Rom> roms;
            bool ok = api.fetch_roms(p.id, roms, err);
            if (ok) {
                std::sort(roms.begin(), roms.end(), [](const Rom& x, const Rom& y) {
                    return lower(x.name) < lower(y.name);
                });
                std::lock_guard<std::mutex> g(load_mu);
                loaded_roms = std::move(roms);
                rom_cache[p.id] = loaded_roms;
            } else {
                std::lock_guard<std::mutex> g(load_mu);
                load_error_msg = err;
            }
            load_error = !ok;
            load_finished = true;
            loading = false;
        });
    }

    // Called from the main loop once the background load has finished.
    void finish_rom_load() {
        if (!load_finished.load()) return;
        load_finished = false;
        if (load_thread.joinable()) load_thread.join();
        // only show results if we are still on the platform they were loaded for
        bool wanted = (screen == Screen::Roms) && !platforms.empty() &&
                      plat_sel >= 0 && plat_sel < (int)platforms.size() &&
                      platforms[plat_sel].id == loading_platform_id;
        if (load_error && wanted) {
            std::string e;
            { std::lock_guard<std::mutex> g(load_mu); e = load_error_msg; load_error_msg.clear(); }
            status_line = "";
            error_msg = "Could not load roms for " + loading_platform_name + ":\n" + e;
            screen = Screen::Error;
        } else if (wanted) {
            std::vector<Rom> roms;
            { std::lock_guard<std::mutex> g(load_mu); roms = std::move(loaded_roms); }
            all_roms = std::move(roms);
            apply_filter();
            rom_sel = 0; rom_page = 0;
            status_line = "";
        } else {
            std::lock_guard<std::mutex> g(load_mu);
            loaded_roms.clear(); load_error_msg.clear();
        }
        // a platform opened while this load was running: load it now
        if (pending_plat_id >= 0) {
            long want = pending_plat_id; pending_plat_id = -1;
            for (int i = 0; i < (int)platforms.size(); i++)
                if (platforms[i].id == want) { plat_sel = i; break; }
            refresh_roms();
        }
    }

    void apply_filter() {
        roms.clear();
        std::string q = lower(search_term);
        for (const auto& r : all_roms) {
            if (hide_downloaded && is_downloaded(r)) continue;
            if (!q.empty() && lower(r.name).find(q) == std::string::npos) continue;
            roms.push_back(r);
        }
        rom_page = 0;
        rom_sel = 0;
    }

    // ---- cover fetching -------------------------------------------------
    SDL_Surface* get_cover(long rom_id) {
        std::lock_guard<std::mutex> g(cover_mu);
        auto it = covers.find(std::to_string(rom_id));
        return it == covers.end() ? nullptr : it->second;
    }

    void cache_cover(long rom_id, SDL_Surface* s) {
        std::lock_guard<std::mutex> g(cover_mu);
        auto it = covers.find(std::to_string(rom_id));
        if (it != covers.end()) { SDL_FreeSurface(it->second); it->second = s; return; }
        covers[std::to_string(rom_id)] = s;
    }

    // Queue covers to fetch. One background worker drains the queue, so
    // requests made while it is busy are not lost (unlike an early-return).
    void preload_covers(const std::vector<Rom>& page) {
        {
            std::lock_guard<std::mutex> g(cover_q_mu);
            for (const auto& r : page) {
                if (get_cover(r.id)) continue;
                bool queued = false;
                for (const auto& q : cover_q) if (q.id == r.id) { queued = true; break; }
                if (!queued && cover_q.size() < 64) cover_q.push_back(r);
            }
        }
        if (cover_fetching.exchange(true)) return;
        std::thread([this]() {
            for (;;) {
                Rom r;
                bool have;
                {
                    std::lock_guard<std::mutex> g(cover_q_mu);
                    have = !cover_q.empty();
                    if (have) { r = cover_q.front(); cover_q.erase(cover_q.begin()); }
                }
                if (!have) break;
                std::string url;
                std::string cache_path = join(exe_dir(), "cache/covers") + "/" + std::to_string(r.id) + ".png";
                // disk cache first
                if (file_exists(cache_path)) {
                    SDL_Surface* s = IMG_Load(cache_path.c_str());
                    if (s) { cache_cover(r.id, s); continue; }
                }
                if (!r.cover_small_path.empty()) url = join(api.server, r.cover_small_path);
                else if (!r.url_cover.empty()) url = r.url_cover;
                else continue;
                mkdirs(join(exe_dir(), "cache/covers"));
                std::string err;
                std::atomic<long long> cdone{0}, ctotal{0};
                long rc = api.download_to(url, cache_path, &cdone, &ctotal, &err, 20);
                if (rc == 200 && file_exists(cache_path) && file_size_of(cache_path) > 100) {
                    SDL_Surface* s = IMG_Load(cache_path.c_str());
                    if (s) cache_cover(r.id, s);
                    else remove(cache_path.c_str());
                } else if (file_exists(cache_path)) remove(cache_path.c_str());
            }
            cover_fetching = false;
        }).detach();
    }

    static long long file_size_of(const std::string& p) {
        struct stat st;
        return stat(p.c_str(), &st) == 0 ? (long long)st.st_size : 0;
    }

    // ---- download -------------------------------------------------------
    void start_download(const Rom& r) {
        if (dl.active) return;
        dl.active = true; dl.cancel = false;
        dl.done = 0; dl.total = 0; dl.phase = 1;
        dl.rom_name = r.name; dl.error.clear(); dl.rom_id = r.id;
        std::string base = dest_dir(r);
        mkdirs(base);
        std::string zip = join(exe_dir(), "cache") + "/dl_" + std::to_string(r.id) + ".zip";
        mkdirs(join(exe_dir(), "cache"));
        dl.dest_path = join(base, r.fs_name);
        if (dl_thread.joinable()) dl_thread.join();
        dl_thread = std::thread([this, r, base, zip]() {
            std::string err;
            std::string url = api.server + "/api/roms/download?rom_ids=" + std::to_string(r.id);
            long rc = api.download_to(url, zip, &dl.done, &dl.total, &err, 0, &dl.cancel);
            if (dl.cancel) { dl.phase = 0; dl.active = false; remove(zip.c_str()); return; }
            if (rc != 200) {
                dl.error = err.empty() ? ("download failed (" + std::to_string(rc) + ")") : err;
                dl.phase = 4; dl.active = false;
                remove(zip.c_str());
                return;
            }
            // extract
            dl.phase = 2;
            std::string first_file;   // first extracted file, for metadata
            FILE* f = fopen(zip.c_str(), "rb");
            if (!f) { dl.error = "cannot open zip"; dl.phase = 4; dl.active = false; return; }
            long fsize = 0; fseek(f, 0, SEEK_END); fsize = ftell(f); fseek(f, 0, SEEK_SET);
            auto entries = mini_zip::read_central(f, fsize);
            bool ok = mini_zip::extract_all(f, entries, [&](const std::string& name, const uint8_t* data, size_t len) {
                // zip entries look like "roms/<fs_slug>/<file>"; the internal
                // structure already matches the device layout, so strip the
                // leading "roms/" and join onto the selected card's base
                // (/roms or /roms2) instead of base (which includes the
                // platform folder and would double it: /roms/nes/nes/...).
                std::string rel = name;
                if (rel.rfind("roms/", 0) == 0) rel = rel.substr(5);
                if (rel.rfind("roms\\", 0) == 0) rel = rel.substr(5);
                std::string out = join(cfg.base(), rel);
                mkdirs(std::filesystem::path(out).parent_path().string());
                FILE* o = fopen(out.c_str(), "wb");
                if (!o) return false;
                fwrite(data, 1, len, o);
                fclose(o);
                if (first_file.empty()) first_file = out;
                return true;
            });
            fclose(f);
            remove(zip.c_str());
            if (!ok) { dl.error = "extract failed"; dl.phase = 4; }
            else {
                // metadata pass: cover art + screenshot + gamelist.xml entry,
                // matching the layout of the existing /roms collection
                finalize_download(r, first_file);
                dl.phase = 3; dl.rom_name = r.name + "  -  saved";
            }
            dl.active = false;
        });
    }

    void cancel_download() {
        if (dl.active && dl.phase == 1) dl.cancel = true;
    }

    // After a successful extraction: download the cover/screenshot into the
    // platform's media folders and register the game in gamelist.xml.
    // Layout matches the existing collection:
    //   <platform>/media/boxes/<name>.jpg    cover art  -> <thumbnail>
    //   <platform>/media/images/<name>.jpg   screenshot -> <image>
    //   <platform>/gamelist.xml              <game> entry
    void finalize_download(const Rom& r, const std::string& file_path) {
        if (file_path.empty()) return;
        namespace fs = std::filesystem;
        std::string dir   = fs::path(file_path).parent_path().string();
        std::string fname = fs::path(file_path).filename().string();
        std::string base  = fs::path(file_path).stem().string();
        std::string disp  = strip_trailing_tags(base);
        if (disp.empty()) disp = base;

        // cover: large -> small -> external url
        std::string cover;
        if (!r.cover_large_path.empty()) cover = join(api.server, r.cover_large_path);
        else if (!r.cover_small_path.empty()) cover = join(api.server, r.cover_small_path);
        else cover = r.url_cover;
        std::string shot = r.screenshot_path;
        if (!shot.empty() && shot[0] == '/') shot = join(api.server, shot);

        std::string box = join(dir, "media/boxes") + "/" + base + ".jpg";
        std::string img = join(dir, "media/images") + "/" + base + ".jpg";
        mkdirs(join(dir, "media/boxes"));
        mkdirs(join(dir, "media/images"));

        bool has_box = false, has_img = false;
        std::atomic<long long> z{0};
        std::string err;
        if (!cover.empty()) {
            long rc = api.download_to(cover, box, &z, &z, &err, 20);
            has_box = (rc == 200 && file_size_of(box) > 0);
            TRACE("finalize: cover rc=%ld -> %s %s\n", rc, box.c_str(), err.c_str());
            if (!has_box) remove(box.c_str());
        }
        if (!shot.empty()) {
            long rc = api.download_to(shot, img, &z, &z, &err, 20);
            has_img = (rc == 200 && file_size_of(img) > 0);
            TRACE("finalize: screenshot rc=%ld -> %s %s\n", rc, img.c_str(), err.c_str());
            if (!has_img) remove(img.c_str());
        }
        if (!has_img && has_box) {
            // no screenshot on the server: reuse the cover art for <image>
            std::ifstream in(box, std::ios::binary);
            std::ofstream o(img, std::ios::binary);
            if (o) o << in.rdbuf();
            has_img = file_exists(img) && file_size_of(img) > 0;
        }
        update_gamelist_xml(dir, base, fname, disp, r, has_box, has_img);
        TRACE("finalize: gamelist updated for %s\n", file_path.c_str());
    }

    // insert (or replace) the <game> entry for the just-downloaded file
    void update_gamelist_xml(const std::string& dir, const std::string& base,
                             const std::string& fname, const std::string& disp,
                             const Rom& r, bool has_box, bool has_img) {
        std::string gp = join(dir, "gamelist.xml");
        std::string path_tag = "<path>./" + xml_escape(fname) + "</path>";
        std::string block = "\t<game>\n";
        block += "\t\t" + path_tag + "\n";
        block += "\t\t<name>" + xml_escape(disp) + "</name>\n";
        if (!r.genre.empty())     block += "\t\t<genre>" + xml_escape(r.genre) + "</genre>\n";
        if (!r.developer.empty()) block += "\t\t<developer>" + xml_escape(r.developer) + "</developer>\n";
        if (!r.publisher.empty()) block += "\t\t<publisher>" + xml_escape(r.publisher) + "</publisher>\n";
        if (r.player_count > 0) {
            char b[16]; snprintf(b, sizeof b, "%ld", r.player_count);
            block += std::string("\t\t<players>") + b + "</players>\n";
        }
        std::string rd = fmt_releasedate(r.first_release_ms);
        if (!rd.empty()) block += "\t\t<releasedate>" + rd + "</releasedate>\n";
        if (!r.summary.empty()) block += "\t\t<desc>" + xml_escape(r.summary) + "</desc>\n";
        if (has_box) block += "\t\t<thumbnail>./media/boxes/" + xml_escape(base) + ".jpg</thumbnail>\n";
        if (has_img) block += "\t\t<image>./media/images/" + xml_escape(base) + ".jpg</image>\n";
        block += "\t</game>\n";

        std::string doc;
        {
            std::ifstream in(gp);
            if (in) { std::ostringstream ss; ss << in.rdbuf(); doc = ss.str(); }
        }
        if (doc.find("</gameList>") == std::string::npos) {
            doc = "<?xml version='1.0' encoding='utf-8'?>\n<gameList>\n" + block + "</gameList>\n";
        } else {
            // drop any previous entry for the same file, then insert the new one
            size_t pos = doc.find(path_tag);
            while (pos != std::string::npos) {
                size_t gs = doc.rfind("\t<game>", pos);
                size_t ge = doc.find("</game>", pos);
                if (gs == std::string::npos || ge == std::string::npos) break;
                size_t end = ge + 7;
                if (end < doc.size() && doc[end] == '\n') end++;
                doc.erase(gs, end - gs);
                pos = doc.find(path_tag);
            }
            size_t ins = doc.rfind("</gameList>");
            doc.insert(ins, block);
        }
        std::ofstream out(gp);
        out << doc;
        out.close();
    }
};

static App g_app;

// ---------------------------------------------------------------- render ---

// ----------------------------------------------------------------- theme ---

// Stitch design tokens (Material 3 style). Dark is the default; Settings can
// switch to the light palette. Field order matches the initialisers below.
struct Theme {
    SDL_Color bg, surface, s_lowest, s_low, s_cont, s_high, s_highest,
        s_bright, s_variant;
    SDL_Color on_surface, on_surface_var, outline, outline_var;
    SDL_Color primary, on_primary, primary_c, on_primary_c;
    SDL_Color secondary, on_secondary, secondary_c, on_secondary_c;
    SDL_Color tertiary, on_tertiary, tertiary_c, on_tertiary_c;
    SDL_Color error, error_c, on_error, on_error_c;
    SDL_Color inv_surface, inv_on_surface, inv_primary;
};

static SDL_Color hx(const char* s) {
    unsigned v = (unsigned)strtoul(s + 1, nullptr, 16);
    return SDL_Color{ (Uint8)(v >> 16), (Uint8)(v >> 8), (Uint8)v, 255 };
}

static const Theme th_dark = {
    hx("#1C1815"), hx("#1C1815"), hx("#14110E"), hx("#241F1B"), hx("#2C2621"),
      hx("#37302A"), hx("#423A33"), hx("#342E29"), hx("#423A33"),
      hx("#F3EDE1"), hx("#C9BFB0"), hx("#948A7C"), hx("#4D443C"),
      hx("#FFB3B1"), hx("#680011"), hx("#C81E32"), hx("#FFFFFF"),
      hx("#FFB77D"), hx("#4D2600"), hx("#904D00"), hx("#FFDCC3"),
      hx("#81D2EC"), hx("#003642"), hx("#005668"), hx("#DBF5FF"),
      hx("#FFB4AB"), hx("#93000A"), hx("#690005"), hx("#FFDAD6"),
      hx("#F3EDE1"), hx("#231D19"), hx("#A10020")
};

static const Theme th_light = {
    hx("#FAF6EE"), hx("#FAF6EE"), hx("#FFFFFF"), hx("#F3EDE1"), hx("#ECE4D6"),
      hx("#E3DAC9"), hx("#D8CEBB"), hx("#FFFDF9"), hx("#E6DEC9"),
      hx("#231D19"), hx("#5C5349"), hx("#7A7064"), hx("#D0C6B4"),
      hx("#A10020"), hx("#FFFFFF"), hx("#C81E32"), hx("#FFFFFF"),
      hx("#904D00"), hx("#FFFFFF"), hx("#FFDCC3"), hx("#4D2600"),
      hx("#005668"), hx("#FFFFFF"), hx("#DBF5FF"), hx("#003642"),
      hx("#BA1A1A"), hx("#FFDAD6"), hx("#FFFFFF"), hx("#93000A"),
      hx("#231D19"), hx("#FAF6EE"), hx("#FFB3B1")
};

static Theme T = th_dark;
static void apply_theme(int light) { T = light ? th_light : th_dark; }

static void fill(SDL_Renderer* r, const SDL_Color& c, int x, int y, int w, int h) {
    SDL_SetRenderDrawColor(r, c.r, c.g, c.b, c.a);
    SDL_Rect rc{x, y, w, h};
    SDL_RenderFillRect(r, &rc);
}
static void box(SDL_Renderer* r, const SDL_Color& c, int x, int y, int w, int h) {
    SDL_SetRenderDrawColor(r, c.r, c.g, c.b, c.a);
    SDL_Rect rc{x, y, w, h};
    SDL_RenderDrawRect(r, &rc);
}

// Rounded-rectangle fill: per-row horizontal inset follows a circle of the
// given radius; rows whose inset would close the row entirely are skipped.
static void rfill(SDL_Renderer* r, const SDL_Color& c, int x, int y, int w, int h, int rad) {
    if (w <= 0 || h <= 0) return;
    if (rad < 2) { fill(r, c, x, y, w, h); return; }
    if (rad > h / 2) rad = h / 2;
    float r2 = (float)rad * rad;
    for (int i = 0; i < h; i++) {
        int t = std::min(i, h - 1 - i);
        float dy = rad - t;
        float dx = dy >= rad ? 0.f : std::sqrt(r2 - dy * dy);
        int inset = (int)std::ceil(rad - dx);
        if (inset * 2 >= w) continue;
        fill(r, c, x + inset, y + i, w - 2 * inset, 1);
    }
}

// Rounded-rectangle outline (1px): per-row side segments plus straight
// top/bottom lines inset by the corner radius.
static void rbox(SDL_Renderer* r, const SDL_Color& c, int x, int y, int w, int h, int rad) {
    if (w <= 1 || h <= 1 || rad < 2) { box(r, c, x, y, w, h); return; }
    if (rad > h / 2) rad = h / 2;
    float r2 = (float)rad * rad;
    for (int i = 1; i < h - 1; i++) {
        int t = std::min(i, h - 1 - i);
        float dy = rad - t;
        float dx = dy >= rad ? 0.f : std::sqrt(r2 - dy * dy);
        int inset = (int)std::ceil(rad - dx);
        if (inset * 2 >= w) continue;
        fill(r, c, x + inset, y + i, 1, 1);
        fill(r, c, x + w - 1 - inset, y + i, 1, 1);
    }
    int span = w - 1 - 2 * rad;
    if (span > 0) {
        fill(r, c, x + rad, y, span, 1);
        fill(r, c, x + rad, y + h - 1, span, 1);
    } else {
        fill(r, c, x + 1, y, w - 2, 1);
        fill(r, c, x + 1, y + h - 1, w - 2, 1);
    }
}

static SDL_Texture* text_tex(SDL_Renderer* r, TTF_Font* f, const std::string& s, const SDL_Color& c) {
    if (!f || s.empty()) return nullptr;
    SDL_Surface* surf = TTF_RenderUTF8_Blended(f, s.c_str(), c);
    if (!surf) return nullptr;
    SDL_Texture* t = SDL_CreateTextureFromSurface(r, surf);
    SDL_FreeSurface(surf);
    return t;
}

static void draw_text(SDL_Renderer* r, TTF_Font* f, const std::string& s, int x, int y,
                      const SDL_Color& c, int* out_w = nullptr, int clip_w = 0) {
    if (s.empty() || !f) return;
    // ellipsis truncation when a pixel clip width is given
    std::string show = s;
    if (clip_w > 0) {
        int w = 0;
        if (TTF_SizeUTF8(f, show.c_str(), &w, nullptr) == 0 && w > clip_w) {
            while (show.size() > 1) {
                show.erase(show.size() - 1);
                std::string trial = show + "...";
                if (TTF_SizeUTF8(f, trial.c_str(), &w, nullptr) != 0) { show = trial; break; }
                if (w <= clip_w) { show = trial; break; }
            }
        }
    }
    SDL_Texture* t = text_tex(r, f, show, c);
    if (!t) return;
    int w, h; SDL_QueryTexture(t, nullptr, nullptr, &w, nullptr); SDL_QueryTexture(t, nullptr, nullptr, nullptr, &h);
    SDL_Rect rc{x, y, w, h};
    SDL_RenderCopy(r, t, nullptr, &rc);
    SDL_DestroyTexture(t);
    if (out_w) *out_w = w;
}

static void draw_text_center(SDL_Renderer* r, TTF_Font* f, const std::string& s, int cx, int y, const SDL_Color& c) {
    if (s.empty() || !f) return;   // SDL_ttf segfaults on a NULL font
    int w, h; TTF_SizeUTF8(f, s.c_str(), &w, &h);
    draw_text(r, f, s, cx - w / 2, y, c);
}

// Gamepad brand glyph (22x14): rounded primary body with the d-pad cross and
// two button dots cut out in the background color.
static void draw_brand(SDL_Renderer* r, int x, int y) {
    rfill(r, T.primary, x, y + 2, 22, 12, 5);
    fill(r, T.bg, x + 4, y + 7, 8, 2);                  // d-pad horizontal bar
    fill(r, T.bg, x + 7, y + 4, 2, 8);                  // d-pad vertical bar
    fill(r, T.bg, x + 15, y + 6, 2, 2);                 // buttons
    fill(r, T.bg, x + 18, y + 9, 2, 2);
}

// Download glyph (10x12): shaft, arrowhead, base bar.
static void draw_dl_icon(SDL_Renderer* r, const SDL_Color& c, int x, int y) {
    fill(r, c, x + 4, y, 2, 5);                                          // shaft
    for (int i = 0; i < 4; i++) fill(r, c, x + i, y + 5 + i, 10 - 2 * i, 1);  // arrowhead
    fill(r, c, x + 1, y + 10, 8, 2);                                      // base
}

// Storage badge text ("SD1 /roms · 28.4 GB") from statvfs on the target base.
static std::string sd_label() {
    const App& a = g_app;
    struct statvfs st;
    char buf[80];
    if (statvfs(a.cfg.base().c_str(), &st) == 0 && st.f_blocks > 0) {
        double free_gb = (double)st.f_bfree * st.f_frsize / (1024.0 * 1024.0 * 1024.0);
        snprintf(buf, sizeof buf, "SD%d %s · %.1f GB", a.cfg.card, a.cfg.base().c_str(), free_gb);
        return buf;
    }
    return "SD" + std::to_string(a.cfg.card) + " " + a.cfg.base();
}


// ------------------------------------------------------------------ input ---

struct PadState {
    bool dpad_up = false, dpad_down = false, dpad_left = false, dpad_right = false;
    bool a = false, b = false, x = false, y = false, start = false, select = false, l = false, rr = false;
};

struct InputEdge {
    bool dpad_up = false, dpad_down = false, dpad_left = false, dpad_right = false;
    bool a = false, b = false, x = false, y = false, start = false, select = false, l = false, rr = false;
};

// ------------------------------------------------------------------ ui ----- 

static const int PLAT_COLS = 6;
static const int ROW_H = 40, ROW_PITCH = 44, ROWS_VISIBLE = 8;
static const int SETTINGS_ROWS = 8;
// On-screen keyboard layout: four 10-key rows plus a full-width space bar.
static const char* OSK_ROWS[] = { "1234567890", "qwertyuiop", "asdfghjkl:", "zxcvbnm./-", " " };

// Pixel-width word wrap measured with TTF_SizeUTF8. Words wider than the
// box are hard-split character by character. Truncates at max_lines with an
// ellipsis appended to the last line (callers clip the remainder).
static std::vector<std::string> wrap_px(TTF_Font* f, const std::string& s, int max_w, int max_lines = 99) {
    std::vector<std::string> out;
    if (!f || max_w <= 0) return out;
    auto width = [&](const std::string& t) { int w = 0; TTF_SizeUTF8(f, t.c_str(), &w, nullptr); return w; };
    std::istringstream iss(s);
    std::string word, line;
    while (iss >> word) {
        while (width(word) > max_w) {           // hard-split an over-wide word
            std::string cut;
            size_t n = 0;
            for (char c : word) {
                if (width(cut + c) > max_w) break;
                cut += c; n++;
            }
            if (n == 0) { n = 1; cut = word.substr(0, 1); }
            if (!line.empty() && width(line + " " + cut) <= max_w) line += " " + cut;
            else { if (!line.empty()) out.push_back(line); line = cut; }
            word = word.substr(n);
            if (out.size() > 200) return out;   // safety cap on huge descriptions
        }
        if (line.empty()) line = word;
        else if (width(line + " " + word) <= max_w) line += " " + word;
        else { out.push_back(line); line = word; }
        if (out.size() > 200) break;
    }
    if (!line.empty()) out.push_back(line);
    if ((int)out.size() > max_lines) {
        if (max_lines <= 0) { out.clear(); return out; }
        out.resize(max_lines);
        out.back() += "...";
    }
    return out;
}

static void move_sel(int dx, int dy) {
    App& a = g_app;
    if (a.screen == Screen::Platforms) {
        if (a.platforms.empty()) return;
        int rows = (int)((a.platforms.size() + PLAT_COLS - 1) / PLAT_COLS);
        int col = a.plat_sel % PLAT_COLS, row = a.plat_sel / PLAT_COLS;
        col = std::max(0, std::min(PLAT_COLS - 1, col + dx));
        row = std::max(0, std::min(rows - 1, row + dy));
        a.plat_sel = std::min(row * PLAT_COLS + col, (int)a.platforms.size() - 1);
    } else if (a.screen == Screen::Roms) {
        if (a.roms.empty()) return;
        a.rom_sel = std::max(0, std::min((int)a.roms.size() - 1, a.rom_sel + dy));
    } else if (a.screen == Screen::Settings) {
        a.settings_sel = std::max(0, std::min(SETTINGS_ROWS - 1, a.settings_sel + dy));
    }
    // Keyboard / Error: handled by their own input code
}

int main(int argc, char** argv) {
    App& a = g_app;
    for (int i = 1; i < argc; i++) {
        std::string s = argv[i];
        if (s == "--headless" && !getenv("SDL_VIDEODRIVER")) setenv("SDL_VIDEODRIVER", "dummy", 1);
    }
    a.cfg.load();
    apply_theme(a.cfg.theme == 1);
    a.api.server = a.cfg.server;
    a.api.token = a.cfg.token;
    a.api.username = a.cfg.username;
    a.api.password = a.cfg.password;
    a.es_map = load_es_map();

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | SDL_INIT_TIMER) != 0) {
        fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    if (TTF_Init() != 0) { fprintf(stderr, "TTF_Init: %s\n", TTF_GetError()); return 1; }
    IMG_Init(IMG_INIT_PNG | IMG_INIT_JPG);

    a.win = SDL_CreateWindow("RomM Downloader", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                             a.W, a.H, SDL_WINDOW_SHOWN);
    if (!a.win) { fprintf(stderr, "window: %s\n", SDL_GetError()); return 1; }
    a.ren = SDL_CreateRenderer(a.win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!a.ren) a.ren = SDL_CreateRenderer(a.win, -1, 0);
    SDL_RenderSetLogicalSize(a.ren, a.W, a.H);

    TRACE("exe_dir=%s\n", exe_dir().c_str());
    std::string fontdir = join(exe_dir(), "fonts");
    a.f_brand = TTF_OpenFont(join(fontdir, "SpaceGrotesk-Bold.ttf").c_str(), 16);
    a.f_h1    = TTF_OpenFont(join(fontdir, "SpaceGrotesk-Bold.ttf").c_str(), 18);
    a.f_row   = TTF_OpenFont(join(fontdir, "Commissioner-SemiBold.ttf").c_str(), 16);
    a.f_lbl   = TTF_OpenFont(join(fontdir, "Commissioner-SemiBold.ttf").c_str(), 12);
    a.f_body  = TTF_OpenFont(join(fontdir, "Commissioner-Regular.ttf").c_str(), 13);
    a.f_mono  = TTF_OpenFont(join(fontdir, "SpaceMono-Regular.ttf").c_str(), 11);
    TRACE("fonts: brand=%p h1=%p row=%p lbl=%p body=%p mono=%p err=%s\n",
          (void*)a.f_brand, (void*)a.f_h1, (void*)a.f_row, (void*)a.f_lbl,
          (void*)a.f_body, (void*)a.f_mono, TTF_GetError());
    if (!a.f_brand || !a.f_h1 || !a.f_row || !a.f_lbl || !a.f_body || !a.f_mono) {
        // fall back to anything on the system
        a.f_brand = a.f_h1 = a.f_row = a.f_lbl =
            TTF_OpenFont("/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf", 16);
        a.f_body = TTF_OpenFont("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", 12);
        a.f_mono = TTF_OpenFont("/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf", 11);
        TRACE("fonts: using DejaVu fallback (%s)\n", TTF_GetError());
    }

    a.refresh_platforms();
    // library is home: open the first platform's rom list right away
    if (!a.platforms.empty()) { a.screen = Screen::Roms; a.refresh_roms(); }

    SDL_GameController* pad = nullptr;
    int dbg_keys = 0, dbg_btns = 0;
    // Open existing joysticks at startup: some drivers never deliver
    // CONTROLLERDEVICEADDED for devices present when the app starts, and the
    // R36S gamepad needs the device's controller database (the launcher
    // exports SDL_GAMECONTROLLERCONFIG_FILE) for SDL to map Start/Select etc.
    // Prefer a joystick SDL could map; otherwise keep the first one (raw
    // button events still arrive and get logged for diagnosis).
    for (int i = 0; i < SDL_NumJoysticks(); i++) {
        const char* jn = SDL_JoystickNameForIndex(i);
        TRACE("joystick %d: '%s' is_gamecontroller=%d\n", i, jn ? jn : "?",
              SDL_IsGameController(i) ? 1 : 0);
        SDL_GameController* c = SDL_GameControllerOpen(i);
        if (!c) { TRACE("  open failed: %s\n", SDL_GetError()); continue; }
        char* mp = SDL_GameControllerMapping(c);
        bool mapped = mp && *mp;
        TRACE("  gamepad '%s' mapping=%s\n", SDL_GameControllerName(c), mapped ? "yes" : "EMPTY");
        SDL_free(mp);
        if (mapped || !pad) { if (pad) SDL_GameControllerClose(pad); pad = c; }
        else SDL_GameControllerClose(c);
    }
    // headless key injection for testing: SDL_TEST_KEYS="a@8,down@12,a@40"
    static std::vector<std::pair<int, SDL_Keycode>> tkeys;
    auto inject_keys = [&](int frame) {
        if (tkeys.empty()) {
            const char* tk = getenv("SDL_TEST_KEYS");
            if (!tk) return;
            std::string s(tk);
            size_t pos = 0;
            while (pos < s.size()) {
                size_t c = s.find(',', pos);
                if (c == std::string::npos) c = s.size();
                std::string item = s.substr(pos, c - pos);
                size_t at = item.rfind('@');
                if (at != std::string::npos) {
                    std::string b = item.substr(0, at);
                    SDL_Keycode k = SDLK_UNKNOWN;
                    if (b == "a") k = SDLK_RETURN;
                    else if (b == "b") k = SDLK_ESCAPE;
                    else if (b == "x") k = SDLK_r;
                    else if (b == "y") k = SDLK_TAB;
                    else if (b == "up") k = SDLK_UP;
                    else if (b == "down") k = SDLK_DOWN;
                    else if (b == "left") k = SDLK_LEFT;
                    else if (b == "right") k = SDLK_RIGHT;
                    else if (b == "start") k = SDLK_F1;
                    else if (b == "select") k = SDLK_F2;
                    if (k != SDLK_UNKNOWN) tkeys.push_back({atoi(item.c_str() + at + 1), k});
                }
                pos = c + 1;
            }
        }
        for (auto& kp : tkeys) {
            if (kp.first == frame) {
                SDL_Event ke{};
                ke.type = SDL_KEYDOWN;
                ke.key.keysym.sym = kp.second;
                SDL_PushEvent(&ke);
            }
        }
    };

    auto pump = [&](InputEdge& e, bool first) {
        e = {};
        SDL_Event ev;
        PadState cur{};
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) { exit(0); }
            if (ev.type == SDL_CONTROLLERDEVICEADDED && !pad) {
                pad = SDL_GameControllerOpen(ev.cdevice.which);
            }
            if (ev.type == SDL_CONTROLLERBUTTONDOWN) {
                if (dbg_btns++ < 60) TRACE("input: controller button %d down\n", (int)ev.cbutton.button);
                switch (ev.cbutton.button) {
                    case SDL_CONTROLLER_BUTTON_A: e.a = true; break;
                    case SDL_CONTROLLER_BUTTON_B: e.b = true; break;
                    case SDL_CONTROLLER_BUTTON_X: e.x = true; break;
                    case SDL_CONTROLLER_BUTTON_Y: e.y = true; break;
                    case SDL_CONTROLLER_BUTTON_START: e.start = true; break;
                    case SDL_CONTROLLER_BUTTON_BACK: e.select = true; break;
                    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER: e.l = true; break;
                    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER: e.rr = true; break;
                    case SDL_CONTROLLER_BUTTON_DPAD_UP: e.dpad_up = true; break;
                    case SDL_CONTROLLER_BUTTON_DPAD_DOWN: e.dpad_down = true; break;
                    case SDL_CONTROLLER_BUTTON_DPAD_LEFT: e.dpad_left = true; break;
                    case SDL_CONTROLLER_BUTTON_DPAD_RIGHT: e.dpad_right = true; break;
                    default: break;
                }
            }
            if (ev.type == SDL_KEYDOWN && !ev.key.repeat) {
                if (dbg_keys++ < 60) TRACE("input: keydown sym=%d scancode=%d name=%s\n",
                                           (int)ev.key.keysym.sym, (int)ev.key.keysym.scancode,
                                           SDL_GetKeyName(ev.key.keysym.sym));
                switch (ev.key.keysym.sym) {
                    case SDLK_UP: case SDLK_w: e.dpad_up = true; break;
                    case SDLK_DOWN: case SDLK_s: e.dpad_down = true; break;
                    case SDLK_LEFT: case SDLK_a: e.dpad_left = true; break;
                    case SDLK_RIGHT: case SDLK_d: e.dpad_right = true; break;
                    case SDLK_RETURN: case SDLK_SPACE: e.a = true; break;
                    case SDLK_BACKSPACE: case SDLK_ESCAPE: e.b = true; break;
                    case SDLK_r: e.x = true; break;
                    case SDLK_TAB: e.y = true; break;
                    case SDLK_p: e.l = true; break;
                    case SDLK_n: e.rr = true; break;
                    case SDLK_F1: e.start = true; break;   // also a test-hook mapping
                    case SDLK_F2: e.select = true; break;
                    default: break;
                }
            }
        }
        if (pad) {
            // dpad via controller buttons (generic mapping) - already covered by events,
            // but also poll axes for analog dpads
            Uint8 hat = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_UP) ? 1 : 0;
            (void)hat;
            // edge detect from polled state
            static bool p[16] = {};
            const Uint8* st = nullptr;
            (void)st;
            auto btn = [&](SDL_GameControllerButton b) {
                bool now = SDL_GameControllerGetButton(pad, b) != 0;
                bool was = p[b];
                p[b] = now;
                return now && !was;
            };
            if (btn(SDL_CONTROLLER_BUTTON_A)) e.a = true;
            if (btn(SDL_CONTROLLER_BUTTON_B)) e.b = true;
            if (btn(SDL_CONTROLLER_BUTTON_X)) e.x = true;
            if (btn(SDL_CONTROLLER_BUTTON_Y)) e.y = true;
            if (btn(SDL_CONTROLLER_BUTTON_START)) e.start = true;
            if (btn(SDL_CONTROLLER_BUTTON_BACK)) e.select = true;
            if (btn(SDL_CONTROLLER_BUTTON_LEFTSHOULDER)) e.l = true;
            if (btn(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)) e.rr = true;
            if (btn(SDL_CONTROLLER_BUTTON_DPAD_UP)) e.dpad_up = true;
            if (btn(SDL_CONTROLLER_BUTTON_DPAD_DOWN)) e.dpad_down = true;
            if (btn(SDL_CONTROLLER_BUTTON_DPAD_LEFT)) e.dpad_left = true;
            if (btn(SDL_CONTROLLER_BUTTON_DPAD_RIGHT)) e.dpad_right = true;
            // left stick as dpad
            int16_t ax = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTX);
            int16_t ay = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY);
            static int lastx = 999, lasty = 999;
            int nx = ax < -12000 ? -1 : ax > 12000 ? 1 : 0;
            int ny = ay < -12000 ? -1 : ay > 12000 ? 1 : 0;
            if (nx && nx != lastx) { if (nx < 0) e.dpad_left = true; else e.dpad_right = true; }
            if (ny && ny != lasty) { if (ny < 0) e.dpad_up = true; else e.dpad_down = true; }
            if (!nx) lastx = 999; if (!ny) lasty = 999;
            lastx = nx ? nx : lastx; lasty = ny ? ny : lasty;
        }
    };

    int kb_x = 0, kb_y = 0;

    // ---- shared chrome -----------------------------------------------------
    // Compact 36px header for the platform grid and settings screens.
    auto draw_header_compact = [&](SDL_Renderer* r, const std::string& crumb) {
        fill(r, T.bg, 0, 0, a.W, 36);
        draw_brand(r, 12, 4);
        draw_text(r, a.f_brand, "RomM", 40, 3, T.on_surface);
        if (!crumb.empty())
            draw_text(r, a.f_mono, "/ " + crumb, 92, 9, T.on_surface_var, nullptr, 300);
        fill(r, T.outline_var, 0, 35, a.W, 1);
    };

    // Platform chip rail inside the library header (y 32..52): up to 5
    // platform chips centered on plat_sel, then search / hide chips and a
    // right-aligned page counter.
    auto draw_rail = [&](SDL_Renderer* r) {
        const int y = 32, h = 20, gap = 6;
        int n = (int)a.platforms.size();
        int start = std::max(0, std::min(a.plat_sel - 2, std::max(0, n - 5)));
        int x = 12;
        for (int i = start; i < n && x < 430; i++) {
            const Platform& p = a.platforms[i];
            std::string label = p.name + " · " + std::to_string(p.rom_count);
            int tw = 0; TTF_SizeUTF8(a.f_mono, label.c_str(), &tw, nullptr);
            int cw2 = tw + 16;
            bool sel = (i == a.plat_sel);
            rfill(r, sel ? T.on_surface : T.s_cont, x, y, cw2, h, h / 2);
            if (!sel) rbox(r, T.outline_var, x, y, cw2, h, h / 2);
            draw_text(r, a.f_mono, label, x + 8, y + 4, sel ? T.bg : T.on_surface, nullptr, cw2 - 16);
            x += cw2 + gap;
        }
        if (!a.search_term.empty() && x < 540) {
            std::string label = "search: " + a.search_term;
            int tw = 0; TTF_SizeUTF8(a.f_mono, label.c_str(), &tw, nullptr);
            int cw2 = std::min(tw + 16, 120);
            rfill(r, T.tertiary_c, x, y, cw2, h, h / 2);
            draw_text(r, a.f_mono, label, x + 8, y + 4, T.on_tertiary_c, nullptr, cw2 - 16);
            x += cw2 + gap;
        }
        {
            std::string label = a.hide_downloaded ? "Hide [OK]" : "Hide [ ]";
            int tw = 0; TTF_SizeUTF8(a.f_mono, label.c_str(), &tw, nullptr);
            int cw2 = tw + 16;
            rfill(r, T.s_cont, x, y, cw2, h, h / 2);
            rbox(r, T.outline_var, x, y, cw2, h, h / 2);
            draw_text(r, a.f_mono, label, x + 8, y + 4, T.on_surface, nullptr, cw2 - 16);
        }
        long pages = std::max(1L, (long)((a.roms.size() + ROWS_VISIBLE - 1) / ROWS_VISIBLE));
        long page = std::min((long)(a.rom_sel / ROWS_VISIBLE), pages - 1) + 1;
        char pg[32]; snprintf(pg, sizeof pg, "L/R · Pg %ld/%ld", page, pages);
        int pw = 0; TTF_SizeUTF8(a.f_mono, pg, &pw, nullptr);
        draw_text(r, a.f_mono, pg, a.W - 12 - pw, y + 4, T.on_surface_var);
    };

    auto draw_footer = [&](SDL_Renderer* r, const char* hints) {
        fill(r, T.outline_var, 0, a.H - 24, a.W, 1);
        draw_text(r, a.f_mono, hints, 12, a.H - 19, T.on_surface_var);
        const char* ver = "v0.1.0 · dArkOS";
        int vw = 0; TTF_SizeUTF8(a.f_mono, ver, &vw, nullptr);
        draw_text(r, a.f_mono, ver, a.W - 12 - vw, a.H - 19, T.on_surface_var);
    };

    // Bottom-center snackbar for transient status messages.
    auto draw_toast = [&](SDL_Renderer* r) {
        if (a.status_line.empty() || SDL_GetTicks() >= a.toast_until) return;
        int tw = 0; TTF_SizeUTF8(a.f_mono, a.status_line.c_str(), &tw, nullptr);
        int pw = std::min(tw + 24, a.W - 24), ph = 26;
        int px = (a.W - pw) / 2, py = a.H - 24 - ph - 8;
        rfill(r, T.inv_surface, px, py, pw, ph, ph / 2);
        draw_text_center(r, a.f_mono, a.status_line, a.W / 2, py + 6, T.inv_on_surface);
    };

    // ---- on-screen keyboard -------------------------------------------------
    auto osk_keyrect = [&](int rr, int cc, int* kx, int* ky, int* kw, int* kh) {
        const int x0 = 13, y0 = 96, kwid = 56, khgt = 50, gap = 6;
        *kh = khgt;
        if (rr < 4) { *kw = kwid; *kx = x0 + cc * (kwid + gap); *ky = y0 + rr * (khgt + gap); }
        else        { *kw = a.W - 2 * x0; *kx = x0; *ky = y0 + 4 * (khgt + gap); }
    };

    auto draw_osk = [&](SDL_Renderer* r) {
        fill(r, T.bg, 0, 0, a.W, a.H);
        draw_text(r, a.f_brand, "Edit " + a.kb_field, 12, 10, T.on_surface);
        rfill(r, T.s_low, 12, 34, a.W - 24, 34, 6);
        rbox(r, T.outline_var, 12, 34, a.W - 24, 34, 6);
        std::string shown = a.kb_value;
        if (shown.size() > 44) shown = "..." + shown.substr(shown.size() - 44);
        draw_text(r, a.f_mono, shown, 22, 44, T.on_surface, nullptr, a.W - 44);
        for (int rr = 0; rr < 5; rr++) {
            int rowlen = rr < 4 ? 10 : 1;
            for (int cc = 0; cc < rowlen; cc++) {
                int kx, ky, kw, kh;
                osk_keyrect(rr, cc, &kx, &ky, &kw, &kh);
                bool sel = (rr == kb_y && cc == kb_x);
                rfill(r, sel ? T.primary_c : (rr == kb_y ? T.s_high : T.s_cont), kx, ky, kw, kh, 8);
                rbox(r, sel ? T.on_surface : T.outline_var, kx, ky, kw, kh, 8);
                std::string s(1, OSK_ROWS[rr][cc]);
                if (s == " ") s = "space";
                draw_text_center(r, a.f_row, s, kx + kw / 2, ky + (kh - 19) / 2,
                                 sel ? T.on_primary_c : T.on_surface);
            }
        }
        draw_text(r, a.f_mono, "A: type   X: backspace   B: done", 13, 384, T.on_surface_var);
    };

    auto handle_kb = [&](InputEdge& e) {
        auto rowlen = [&](int rr) -> int { return rr < 4 ? 10 : 1; };
        if (e.dpad_left)  { kb_x--; if (kb_x < 0) kb_x = rowlen(kb_y) - 1; }
        if (e.dpad_right) { kb_x = (kb_x + 1) % rowlen(kb_y); }
        if (e.dpad_up)    { kb_y = (kb_y + 4) % 5; kb_x = std::min(kb_x, rowlen(kb_y) - 1); }
        if (e.dpad_down)  { kb_y = (kb_y + 1) % 5; kb_x = std::min(kb_x, rowlen(kb_y) - 1); }
        if (e.a) {   // type the selected character
            const char* rstr = OSK_ROWS[kb_y];
            if (kb_x < (int)strlen(rstr)) a.kb_value += rstr[kb_x];
        }
        if (e.x) { if (!a.kb_value.empty()) a.kb_value.pop_back(); }
        if (e.b || e.start) {
            if (a.kb_field == "search") {
                a.search_term = a.kb_value;
                a.apply_filter();
                a.screen = Screen::Roms;
            } else {
                if (a.kb_field == "server") a.cfg.server = a.kb_value;
                else if (a.kb_field == "username") a.cfg.username = a.kb_value;
                else if (a.kb_field == "password") a.cfg.password = a.kb_value;
                else if (a.kb_field == "token") a.cfg.token = a.kb_value;
                a.api.server = a.cfg.server;
                a.api.token = a.cfg.token;
                a.api.username = a.cfg.username;
                a.api.password = a.cfg.password;
                a.api.invalidate_auth();   // re-login with the new credentials
                a.cfg.save();
                a.screen = a.prev_screen == Screen::Keyboard ? Screen::Settings : a.prev_screen;
            }
        }
    };

    bool running = true;
    InputEdge e;
    Uint32 last = SDL_GetTicks();
    bool first = true;
    while (running) {
        Uint32 now = SDL_GetTicks();
        // simple frame pacing for dummy driver
        if (getenv("SDL_VIDEODRIVER") && strcmp(getenv("SDL_VIDEODRIVER"), "dummy") == 0) {
            // don't pump here: a press landing in this window would have its
            // edge consumed and thrown away (e resets on every pump call).
            // Letting SDL events queue means the processing pump below sees
            // them, and polled edge state isn't advanced behind its back.
            if (now - last < 33) { SDL_Delay(1); continue; }
        }
        last = now;

        static int mframe = 0;
        inject_keys(++mframe);
        pump(e, first);
        first = false;

        // global: select cancels the download; start quits (except while typing)
        bool sel_on_active = false;
        if (e.select) { sel_on_active = (a.dl.phase == 1); a.cancel_download(); }
        if (e.start && a.screen != Screen::Keyboard) running = false;

        switch (a.screen) {
        case Screen::Platforms: {
            if (e.dpad_up) move_sel(0, -1);
            if (e.dpad_down) move_sel(0, 1);
            if (e.dpad_left) move_sel(-1, 0);
            if (e.dpad_right) move_sel(1, 0);
            if ((e.a || e.b) && !a.platforms.empty()) { a.screen = Screen::Roms; a.refresh_roms(); }
            if (e.x) a.refresh_platforms();
            if (e.y) { a.prev_screen = Screen::Platforms; a.screen = Screen::Settings; }
            break;
        }
        case Screen::Roms: {
            // A/B dismiss a finished/errored download dialog instead of acting
            if ((a.dl.phase == 3 || a.dl.phase == 4) && (e.a || e.b)) {
                a.dl.phase = 0; e.a = e.b = false;
            }
            if (!a.roms.empty()) {
                if (e.dpad_up)     a.rom_sel = std::max(0, a.rom_sel - 1);
                if (e.dpad_down)   a.rom_sel = std::min((int)a.roms.size() - 1, a.rom_sel + 1);
                // left/right walk the platform rail (chip strip)
                if (e.dpad_left && a.plat_sel > 0) { a.plat_sel--; a.refresh_roms(); }
                if (e.dpad_right && a.plat_sel + 1 < (int)a.platforms.size()) { a.plat_sel++; a.refresh_roms(); }
                // shoulders page the list
                if (e.l)  a.rom_sel = std::max(0, a.rom_sel - ROWS_VISIBLE);
                if (e.rr) a.rom_sel = std::min((int)a.roms.size() - 1, a.rom_sel + ROWS_VISIBLE);
                if (e.x) { a.hide_downloaded = !a.hide_downloaded; a.apply_filter(); }
                if (e.y) { // search
                    a.kb_field = "search"; a.kb_value = a.search_term;
                    kb_x = kb_y = 0;
                    a.prev_screen = Screen::Roms;
                    a.screen = Screen::Keyboard;
                }
                if (e.a) {
                    const Rom& r = a.roms[a.rom_sel];
                    if (a.is_downloaded(r)) {
                        a.status_line = "Already on device";
                        a.toast_until = SDL_GetTicks() + 1800;
                    } else {
                        a.start_download(r);
                    }
                }
                // preload cover for the selected rom (+2 ahead); deduped
                std::vector<Rom> need;
                for (int d = 0; d < 3; d++) {
                    long idx = a.rom_sel + d;
                    if (idx < (long)a.roms.size()) need.push_back(a.roms[idx]);
                }
                a.preload_covers(need);
            }
            // SELECT opens search only when it was not a download-cancel
            if (e.select && !sel_on_active && !a.roms.empty()) {
                a.kb_field = "search"; a.kb_value = a.search_term;
                kb_x = kb_y = 0;
                a.prev_screen = Screen::Roms;
                a.screen = Screen::Keyboard;
            }
            // B keeps the search filter (it survives platform switches)
            if (e.b) { a.screen = Screen::Platforms; a.load_cancel = true; }
            break;
        }
        case Screen::Settings: {
            if (e.dpad_up) move_sel(0, -1);
            if (e.dpad_down) move_sel(0, 1);
            // left/right toggles the storage card and theme rows
            if ((e.dpad_left || e.dpad_right) && a.settings_sel == 4) {
                a.cfg.card = a.cfg.card == 1 ? 2 : 1; TRACE("settings: card -> %d\n", a.cfg.card);
                a.cfg.save();
            }
            if ((e.dpad_left || e.dpad_right) && a.settings_sel == 5) {
                a.cfg.theme = a.cfg.theme ? 0 : 1;
                apply_theme(a.cfg.theme == 1);
                a.cfg.save();
            }
            if (e.a) {
                switch (a.settings_sel) {
                    case 0: a.kb_field = "server"; a.kb_value = a.cfg.server; kb_x = kb_y = 0; a.prev_screen = Screen::Settings; a.screen = Screen::Keyboard; break;
                    case 1: a.kb_field = "username"; a.kb_value = a.cfg.username; kb_x = kb_y = 0; a.prev_screen = Screen::Settings; a.screen = Screen::Keyboard; break;
                    case 2: a.kb_field = "password"; a.kb_value = a.cfg.password; kb_x = kb_y = 0; a.prev_screen = Screen::Settings; a.screen = Screen::Keyboard; break;
                    case 3: a.kb_field = "token"; a.kb_value = a.cfg.token; kb_x = kb_y = 0; a.prev_screen = Screen::Settings; a.screen = Screen::Keyboard; break;
                    case 4: a.cfg.card = a.cfg.card == 1 ? 2 : 1; a.cfg.save(); break;
                    case 5: a.cfg.theme = a.cfg.theme ? 0 : 1; apply_theme(a.cfg.theme == 1); a.cfg.save(); break;
                    case 6: { // save & reconnect
                        a.cfg.save();
                        a.api.server = a.cfg.server;
                        a.api.token = a.cfg.token;
                        a.api.username = a.cfg.username;
                        a.api.password = a.cfg.password;
                        a.api.invalidate_auth();
                        a.status_line = "Saved - reconnecting...";
                        a.toast_until = SDL_GetTicks() + 2500;
                        a.refresh_platforms();
                        if (a.screen != Screen::Error)
                            a.screen = a.platforms.empty() ? Screen::Platforms : Screen::Roms;
                        break;
                    }
                    case 7: { // test connection
                        std::vector<Platform> tp; std::string terr;
                        if (a.api.fetch_platforms(tp, terr) && !tp.empty()) {
                            a.status_line = "Server OK (" + std::to_string(tp.size()) + " platforms)";
                        } else {
                            a.status_line = "Test failed: " + (terr.empty() ? std::string("no response") : terr);
                        }
                        a.toast_until = SDL_GetTicks() + 3500;
                        break;
                    }
                }
            }
            if (e.b) {
                a.cfg.save();
                // never trap on Settings: an OSK round-trip leaves prev_screen
                // pointing back here, so fall through to the library instead.
                a.screen = (a.prev_screen == Screen::Platforms || a.prev_screen == Screen::Roms)
                               ? a.prev_screen
                               : (a.platforms.empty() ? Screen::Platforms : Screen::Roms);
            }
            break;
        }
        case Screen::Keyboard: {
            handle_kb(e);
            break;
        }
        case Screen::Error: {
            if (e.a || e.b) { a.screen = a.platforms.empty() ? Screen::Platforms : Screen::Roms; a.error_msg.clear(); }
            break;
        }
        }

        a.finish_rom_load();

        // auto-dismiss the "saved" dialog so it can never stick on screen
        {
            static Uint32 dlg_at = 0;
            if (a.dl.phase == 3) {
                if (!dlg_at) dlg_at = SDL_GetTicks();
                else if (SDL_GetTicks() - dlg_at > 4000) { a.dl.phase = 0; dlg_at = 0; }
            } else dlg_at = 0;
        }

        // ---- draw ----
        fill(a.ren, T.bg, 0, 0, a.W, a.H);
        switch (a.screen) {
        case Screen::Platforms: {
            draw_header_compact(a.ren, "Platforms");
            const int y0 = 42, cw = (a.W - 24) / PLAT_COLS, ch = 76, pitch = 82;
            const int vis_rows = 5;
            const int total_rows = (int)((a.platforms.size() + PLAT_COLS - 1) / PLAT_COLS);
            // scroll the grid so the selected tile is always fully visible
            const int first_row = std::max(0, std::min(a.plat_sel / PLAT_COLS - vis_rows + 1,
                                                       std::max(0, total_rows - vis_rows)));
            for (size_t i = 0; i < a.platforms.size(); i++) {
                int col = i % PLAT_COLS, row = (int)i / PLAT_COLS - first_row;
                if (row < 0) continue;
                if (row >= vis_rows) break;
                bool sel = ((int)i == a.plat_sel);
                int x = 12 + col * cw + 3, y = y0 + row * pitch, tw = cw - 6;
                rfill(a.ren, sel ? T.s_high : T.s_low, x, y, tw, ch, 8);
                rbox(a.ren, sel ? T.primary : T.outline_var, x, y, tw, ch, 8);
                if (sel) rbox(a.ren, T.primary, x + 1, y + 1, tw - 2, ch - 2, 7);
                const Platform& p = a.platforms[i];
                // platform logo graphic, fitted into the tile
                SDL_Surface* logo = a.get_logo(!p.fs_slug.empty() ? p.fs_slug : p.slug);
                if (logo && logo->w > 0 && logo->h > 0) {
                    int bw = cw - 22, bh = ch - 34;
                    int s = std::min(bw * 256 / logo->w, bh * 256 / logo->h);   // scaled by 256
                    int dw = logo->w * s / 256, dh = logo->h * s / 256;
                    SDL_Texture* t = SDL_CreateTextureFromSurface(a.ren, logo);
                    SDL_Rect dst{x + (tw - dw) / 2, y + 6 + (bh - dh) / 2, dw, dh};
                    SDL_RenderCopy(a.ren, t, nullptr, &dst);
                    SDL_DestroyTexture(t);
                } else {
                    // fallback: initials
                    std::string ini;
                    for (char c : p.name) if (isalpha((unsigned char)c)) ini += (char)toupper((unsigned char)c);
                    if (ini.size() > 2) ini = ini.substr(0, 2);
                    if (ini.empty()) ini = "??";
                    draw_text_center(a.ren, a.f_row, ini, x + tw / 2, y + 19, sel ? T.primary : T.on_surface);
                }
                // name (clipped) + rom count
                draw_text(a.ren, a.f_mono, p.name, x + 6, y + ch - 26, sel ? T.on_surface : T.on_surface_var, nullptr, tw - 18);
                char cnt[32]; snprintf(cnt, sizeof cnt, "%ld roms", p.rom_count);
                draw_text(a.ren, a.f_mono, cnt, x + 6, y + ch - 13, sel ? T.primary : T.on_surface_var);
            }
            if (a.platforms.empty())
                draw_text_center(a.ren, a.f_body, a.status_line.empty() ? "No platforms" : a.status_line, a.W / 2, a.H / 2, T.on_surface_var);
            draw_footer(a.ren, "A=Open  B=Library  X=Refresh  Y=Settings");
            break;
        }
        case Screen::Roms: {
            // ---- header: brand, breadcrumb, status pills, chip rail ----
            fill(a.ren, T.bg, 0, 0, a.W, 60);
            draw_brand(a.ren, 12, 8);
            draw_text(a.ren, a.f_brand, "RomM", 38, 6, T.on_surface);
            Platform empty_plat;
            const Platform& p = a.plat_sel < (int)a.platforms.size() ? a.platforms[a.plat_sel] : empty_plat;
            if (!p.name.empty())
                draw_text(a.ren, a.f_mono, "/ " + p.name, 98, 10, T.on_surface_var, nullptr, 300);
            {   // right-aligned pills: connection state, then storage badge
                const int ph = 20, py = 8;
                std::string sdl = sd_label();
                int sw = 0; TTF_SizeUTF8(a.f_mono, sdl.c_str(), &sw, nullptr);
                int spw = sw + 16, sx = a.W - 12 - spw;
                rfill(a.ren, T.s_high, sx, py, spw, ph, ph / 2);
                draw_text(a.ren, a.f_mono, sdl, sx + 8, py + 4, T.on_surface, nullptr, spw - 16);
                bool on = a.api.online.load();
                const char* st = on ? "Online" : "Offline";
                int ow2 = 0; TTF_SizeUTF8(a.f_mono, st, &ow2, nullptr);
                int opw = ow2 + 16, ox2 = sx - 6 - opw;
                rfill(a.ren, on ? T.tertiary_c : T.error_c, ox2, py, opw, ph, ph / 2);
                draw_text(a.ren, a.f_mono, st, ox2 + 8, py + 4, on ? T.on_tertiary_c : T.on_error_c, nullptr, opw - 16);
            }
            draw_rail(a.ren);
            fill(a.ren, T.outline_var, 0, 59, a.W, 1);

            // loading state
            if (a.loading.load() && a.roms.empty()) {
                draw_text_center(a.ren, a.f_body, "Loading " + p.name + "...", a.W / 2, a.H / 2 - 44, T.on_surface);
                long cur = a.api.prog_cur.load(), tot = a.api.prog_tot.load();
                if (tot > 0) {
                    char pr[96]; snprintf(pr, sizeof pr, "%ld / %ld", cur, tot);
                    draw_text_center(a.ren, a.f_mono, pr, a.W / 2, a.H / 2 - 10, T.on_surface_var);
                    int tx = a.W / 2 - 120, ty = a.H / 2 + 14;
                    rfill(a.ren, T.s_lowest, tx, ty, 240, 14, 7);
                    rbox(a.ren, T.secondary, tx, ty, 240, 14, 7);
                    float frac = (float)cur / (float)tot;
                    if (frac > 0) rfill(a.ren, T.primary, tx + 2, ty + 2, (int)(236 * frac), 10, 5);
                }
                draw_text_center(a.ren, a.f_mono, "B: back", a.W / 2, a.H / 2 + 44, T.on_surface_var);
                break;
            }
            if (a.roms.empty()) {
                draw_text_center(a.ren, a.f_body,
                                 a.status_line.empty() ? "No roms" : a.status_line,
                                 a.W / 2, a.H / 2, T.on_surface_var);
                draw_footer(a.ren, "A=Download  X=Hide owned  SELECT=Search  B=Platforms");
                break;
            }

            // ---- left: rom list (250px column, 8 rows) -------------------
            const int LX = 12, LW = 250, LY = 64;
            int first = std::max(0, std::min(a.rom_sel - 3, (int)a.roms.size() - ROWS_VISIBLE));
            for (int i = 0; i < ROWS_VISIBLE; i++) {
                long idx = first + i;
                if (idx >= (long)a.roms.size()) break;
                const Rom& rr = a.roms[idx];
                int y = LY + i * ROW_PITCH;
                bool sel = ((int)idx == a.rom_sel);
                rfill(a.ren, sel ? T.s_high : T.s_low, LX, y, LW, ROW_H, 8);
                if (sel) {
                    rbox(a.ren, T.primary, LX, y, LW, ROW_H, 8);
                    rbox(a.ren, T.primary, LX + 1, y + 1, LW - 2, ROW_H - 2, 7);
                }
                draw_text(a.ren, a.f_row, rr.name, LX + 10, y + 4, sel ? T.on_surface : T.on_surface_var, nullptr, 176);
                std::string reg = region_of(rr.name);
                std::string sub = human_size(rr.size);
                if (!reg.empty()) sub = reg + " · " + sub;
                draw_text(a.ren, a.f_mono, sub, LX + 10, y + 24, T.on_surface_var, nullptr, 150);
                if (a.is_downloaded(rr)) {
                    rfill(a.ren, T.tertiary_c, LX + LW - 46, y + 13, 32, 14, 7);
                    draw_text_center(a.ren, a.f_mono, "OK", LX + LW - 30, y + 15, T.on_tertiary_c);
                } else {
                    rfill(a.ren, T.secondary_c, LX + LW - 46, y + 13, 32, 14, 7);
                    draw_text_center(a.ren, a.f_mono, "ZIP", LX + LW - 30, y + 15, T.on_secondary_c);
                }
                draw_text(a.ren, a.f_mono, ">", LX + LW - 13, y + 12, sel ? T.primary : T.on_surface_var);
            }

            // ---- right: inspector card -----------------------------------
            const int CX = 274, CY = 62, CDW = 354, CHT = 378;
            rfill(a.ren, T.s_low, CX, CY, CDW, CHT, 8);
            rbox(a.ren, T.outline_var, CX, CY, CDW, CHT, 8);
            const Rom& r = a.roms[a.rom_sel];
            // cover, 120x160 fitted
            {
                SDL_Surface* cov = a.get_cover(r.id);
                bool have = cov && cov->w > 0 && cov->h > 0;
                if (have) {
                    SDL_Texture* t = SDL_CreateTextureFromSurface(a.ren, cov);
                    int tw, th;
                    SDL_QueryTexture(t, nullptr, nullptr, &tw, &th);
                    float s = std::min(120.f / tw, 160.f / th);
                    int dw = (int)(tw * s), dh = (int)(th * s);
                    SDL_Rect cr{CX + 12 + (120 - dw) / 2, CY + 12 + (160 - dh) / 2, dw, dh};
                    SDL_RenderCopy(a.ren, t, nullptr, &cr);
                    SDL_DestroyTexture(t);
                } else {
                    rfill(a.ren, T.s_cont, CX + 12, CY + 12, 120, 160, 4);
                    draw_text_center(a.ren, a.f_mono, "NO COVER", CX + 72, CY + 84, T.on_surface_var);
                }
                rbox(a.ren, T.outline_var, CX + 12, CY + 12, 120, 160, 4);
            }
            const int rx = CX + 144, rw = 198;   // 418..616
            // chip row: platform · region · genre
            {
                std::string chips;
                if (!p.name.empty()) chips = p.name;
                std::string reg = region_of(r.name);
                if (!reg.empty()) { if (!chips.empty()) chips += " · "; chips += reg; }
                if (!r.genre.empty()) { if (!chips.empty()) chips += " · "; chips += r.genre; }
                if (!chips.empty()) {
                    int chw = 0; TTF_SizeUTF8(a.f_mono, chips.c_str(), &chw, nullptr);
                    chw = std::min(chw + 16, rw);
                    rfill(a.ren, T.s_cont, rx, CY + 12, chw, 16, 8);
                    draw_text(a.ren, a.f_mono, chips, rx + 8, CY + 14, T.on_surface, nullptr, chw - 16);
                }
            }
            // title, up to two lines
            {
                auto lines = wrap_px(a.f_h1, r.name, rw, 2);
                int ty = CY + 34;   // 96
                for (const auto& ln : lines) {
                    draw_text(a.ren, a.f_h1, ln, rx, ty, T.on_surface, nullptr, rw);
                    ty += 22;
                }
            }
            // subtitle: developer · year · genre
            {
                std::string sub;
                if (!r.developer.empty()) sub = r.developer;
                std::string rd = fmt_releasedate(r.first_release_ms);
                if (!rd.empty()) { if (!sub.empty()) sub += " · "; sub += rd.substr(0, 4); }
                if (!r.genre.empty()) { if (!sub.empty()) sub += " · "; sub += r.genre; }
                if (!sub.empty())
                    draw_text(a.ren, a.f_body, sub, rx, CY + 82, T.on_surface_var, nullptr, rw);
            }
            // description, up to four lines
            {
                std::string desc = r.summary.empty() ? std::string("No description available.") : r.summary;
                auto lines = wrap_px(a.f_body, desc, rw, 4);
                int ty = CY + 102;   // 164
                for (const auto& ln : lines) {
                    draw_text(a.ren, a.f_body, ln, rx, ty, T.on_surface_var, nullptr, rw);
                    ty += 16;
                }
            }
            // technical details box
            rbox(a.ren, T.outline_var, CX + 12, CY + 182, CDW - 24, 88, 6);
            {
                const int ix = CX + 22;   // 296
                const char* tlbl[] = {"ROM FILE", "FILE SIZE", "TARGET FOLDER", "VERIFICATION"};
                std::string tval[4] = {
                    r.fs_name.empty() ? r.name : r.fs_name,
                    human_size(r.size),
                    a.dest_dir(r),
                    "n/a"
                };
                for (int i = 0; i < 4; i++) {
                    int ty = CY + 186 + i * 20;   // 248 + i*20
                    draw_text(a.ren, a.f_lbl, tlbl[i], ix, ty, T.on_surface_var, nullptr, 100);
                    draw_text(a.ren, a.f_mono, tval[i], ix + 104, ty + 1, T.on_surface, nullptr, 206);
                }
            }
            // progress (only while this rom is downloading/extracting)
            int ph = a.dl.phase.load();
            bool dl_here = (ph == 1 || ph == 2) && a.dl.rom_id == r.id;
            if (dl_here) {
                float frac = a.dl.total > 0 ? (float)a.dl.done / (float)a.dl.total : 0.f;
                rfill(a.ren, T.secondary_c, CX + 12, CY + 286, CDW - 24, 32, 6);
                rbox(a.ren, T.secondary, CX + 12, CY + 286, CDW - 24, 32, 6);
                std::string ptxt = ph == 1 ? "Downloading to " + a.dl.dest_path + "..." : std::string("Extracting...");
                char pct[16]; snprintf(pct, sizeof pct, "%d%%", (int)(frac * 100));
                int pw3 = 0; TTF_SizeUTF8(a.f_mono, pct, &pw3, nullptr);
                draw_text(a.ren, a.f_mono, ptxt, CX + 24, CY + 290, T.on_secondary_c, nullptr, CDW - 48 - pw3 - 8);
                draw_text(a.ren, a.f_mono, pct, CX + CDW - 24 - pw3, CY + 290, T.on_secondary_c);
                int tx = CX + 24, tw2 = CDW - 48;
                rfill(a.ren, T.s_lowest, tx, CY + 308, tw2, 6, 3);
                rbox(a.ren, T.secondary, tx, CY + 308, tw2, 6, 3);
                if (frac > 0) rfill(a.ren, T.primary, tx + 1, CY + 309, (int)((tw2 - 2) * frac), 4, 2);
            }
            // action buttons
            {
                bool owned = a.is_downloaded(r);
                int byy = dl_here ? 396 : 352;
                rfill(a.ren, owned ? T.tertiary_c : T.primary, CX + 12, byy, 170, 32, 8);
                draw_dl_icon(a.ren, owned ? T.on_tertiary_c : T.on_primary, CX + 30, byy + 10);
                draw_text(a.ren, a.f_row, owned ? "Owned" : "Download ROM", CX + 48, byy + 7,
                          owned ? T.on_tertiary_c : T.on_primary, nullptr, 120);
                rfill(a.ren, T.s_cont, CX + 192, byy, 150, 32, 8);
                rbox(a.ren, T.outline_var, CX + 192, byy, 150, 32, 8);
                draw_text_center(a.ren, a.f_row, "Settings", CX + 192 + 75, byy + 7, T.on_surface);
            }

            // ---- download overlay (background downloads) / saved card ----
            if (a.dl.phase == 3) {
                const int ox = 120, oy = 390, ow = 400, oh = 44;
                rfill(a.ren, T.s_cont, ox, oy, ow, oh, 8);
                rbox(a.ren, T.tertiary, ox, oy, ow, oh, 8);
                draw_text(a.ren, a.f_mono, "Saved: " + a.dl.dest_path, ox + 12, oy + 6, T.on_surface, nullptr, ow - 24);
                draw_text(a.ren, a.f_mono, "A/B: dismiss", ox + 12, oy + 24, T.on_surface_var, nullptr, ow - 24);
            } else if (a.dl.phase == 4 ||
                       ((a.dl.phase == 1 || a.dl.phase == 2) && a.dl.rom_id != r.id)) {
                const int ox = 90, oy = 150, ow = 460, oh = 150;
                rfill(a.ren, T.s_cont, ox, oy, ow, oh, 8);
                rbox(a.ren, T.outline_var, ox, oy, ow, oh, 8);
                draw_text(a.ren, a.f_body, a.dl.rom_name, ox + 16, oy + 14, T.on_surface, nullptr, ow - 32);
                if (a.dl.phase == 1) {
                    float frac = a.dl.total > 0 ? (float)a.dl.done / (float)a.dl.total : 0.f;
                    char pct[96];
                    snprintf(pct, sizeof pct, "%s / %s  (%d%%)", human_size(a.dl.done).c_str(),
                             human_size(a.dl.total).c_str(), (int)(frac * 100));
                    draw_text(a.ren, a.f_mono, pct, ox + 16, oy + 44, T.on_surface_var, nullptr, ow - 32);
                    rfill(a.ren, T.s_lowest, ox + 16, oy + 66, ow - 32, 8, 4);
                    rbox(a.ren, T.secondary, ox + 16, oy + 66, ow - 32, 8, 4);
                    if (frac > 0) rfill(a.ren, T.primary, ox + 17, oy + 67, (int)((ow - 34) * frac), 6, 3);
                    draw_text(a.ren, a.f_mono, "Downloading to " + a.dl.dest_path, ox + 16, oy + 84, T.on_surface_var, nullptr, ow - 32);
                    draw_text(a.ren, a.f_mono, "SELECT: cancel", ox + 16, oy + 118, T.on_surface_var);
                } else if (a.dl.phase == 2) {
                    draw_text(a.ren, a.f_body, "Extracting...", ox + 16, oy + 60, T.on_surface);
                } else if (a.dl.phase == 4) {
                    draw_text(a.ren, a.f_body, "Error: " + a.dl.error, ox + 16, oy + 50, T.error, nullptr, ow - 32);
                    draw_text(a.ren, a.f_mono, "A/B: dismiss", ox + 16, oy + 118, T.on_surface_var);
                }
            }
            draw_footer(a.ren, "A=Download  X=Hide owned  SELECT=Search  B=Platforms");
            break;
        }
        case Screen::Settings: {
            draw_header_compact(a.ren, "Settings");
            const char* labels[8] = {
                "Server URL", "Username", "Password (JWT Auth)", "API Token (Optional)",
                "Target SD Card", "Theme", "Save & Reconnect", "Test Connection"
            };
            std::string tok = a.cfg.token;
            if (tok.size() > 14) tok = tok.substr(0, 10) + "..." + tok.substr(tok.size() - 4);
            std::string values[8] = {
                a.cfg.server.empty() ? std::string("(not set)") : a.cfg.server,
                a.cfg.username.empty() ? std::string("(empty = use API token)") : a.cfg.username,
                a.cfg.password.empty() ? std::string("(empty)") : std::string(a.cfg.password.size(), '*'),
                tok.empty() ? std::string("(empty)") : tok,
                std::string("SD") + (a.cfg.card == 1 ? "1 " : "2 ") + (a.cfg.card == 1 ? a.cfg.base1 : a.cfg.base2),
                a.cfg.theme == 1 ? "Light" : "Dark",
                "apply and reload platforms",
                "ping the RomM server"
            };
            for (int i = 0; i < 8; i++) {
                int y = 46 + i * 48;
                bool sel = i == a.settings_sel;
                const int rh = 42;
                rfill(a.ren, sel ? T.s_high : T.s_low, 12, y, a.W - 24, rh, 8);
                rbox(a.ren, sel ? T.primary : T.outline_var, 12, y, a.W - 24, rh, 8);
                if (sel) rbox(a.ren, T.primary, 13, y + 1, a.W - 26, rh - 2, 7);
                draw_text(a.ren, a.f_row, labels[i], 26, y + 5, T.on_surface, nullptr, 260);
                draw_text(a.ren, a.f_mono, values[i], 26, y + 24, sel ? T.on_surface : T.on_surface_var, nullptr, a.W - 220);
                if (i < 4) {
                    const char* badge = "A · KEYBOARD";
                    int bw = 0; TTF_SizeUTF8(a.f_lbl, badge, &bw, nullptr);
                    bw += 16;
                    int bx = a.W - 26 - bw;
                    rfill(a.ren, T.s_cont, bx, y + 13, bw, 16, 8);
                    rbox(a.ren, T.outline_var, bx, y + 13, bw, 16, 8);
                    draw_text(a.ren, a.f_lbl, badge, bx + 8, y + 15, T.on_surface_var, nullptr, bw - 16);
                }
            }
            draw_footer(a.ren, "B=Back  A=Edit/Toggle  L/R=Values");
            break;
        }
        case Screen::Keyboard: {
            draw_osk(a.ren);
            break;
        }
        case Screen::Error: {
            fill(a.ren, T.bg, 0, 0, a.W, 36);
            draw_brand(a.ren, 12, 4);
            draw_text(a.ren, a.f_brand, "RomM", 40, 3, T.on_surface);
            draw_text(a.ren, a.f_brand, "/ Error", 92, 3, T.error);
            fill(a.ren, T.outline_var, 0, 35, a.W, 1);
            std::string msg = a.error_msg.empty() ? std::string("Unknown error") : a.error_msg;
            for (auto& ch : msg) if (ch == '\n') ch = ' ';
            auto lines = wrap_px(a.f_body, msg, a.W - 48, 12);
            int y = 56;
            for (const auto& l : lines) {
                if (y > a.H - 60) break;
                draw_text(a.ren, a.f_body, l, 24, y, T.on_surface, nullptr, a.W - 48);
                y += 18;
            }
            draw_footer(a.ren, "A/B: continue");
            break;
        }
        }
        draw_toast(a.ren);
        SDL_RenderPresent(a.ren);

        // headless quit-after-N-frames for testing cleanup path
        if (const char* qa = getenv("SDL_TEST_QUIT_AFTER")) {
            static int qframes = 0;
            if (++qframes >= atoi(qa)) running = false;
        }
        // headless screenshot for testing: SDL_TEST_SHOT=/path.png N frames
        if (const char* shot = getenv("SDL_TEST_SHOT")) {
            static int frames = 0;
            int want = atoi(strchr(shot, '=') ? strchr(shot, '=') + 1 : shot);
            (void)want;
            if (++frames >= 5) {
                // parse "path:frames"
                std::string sp(shot);
                auto cp = sp.find(':');
                std::string path = cp == std::string::npos ? sp : sp.substr(0, cp);
                int nframes = cp == std::string::npos ? 5 : atoi(sp.c_str() + cp + 1);
                if (frames >= nframes) {
                    SDL_Surface* s = SDL_CreateRGBSurfaceWithFormat(0, a.W, a.H, 32, SDL_PIXELFORMAT_RGBA32);
                    SDL_RenderReadPixels(a.ren, nullptr, SDL_PIXELFORMAT_RGBA32, s->pixels, s->pitch);
                    IMG_SavePNG(s, path.c_str());
                    SDL_FreeSurface(s);
                    printf("shot saved %s\n", path.c_str());
                    running = false;
                }
            }
        }
    }

    TRACE("cleanup: start\n");
    if (pad) { SDL_GameControllerClose(pad); TRACE("cleanup: pad\n"); }
    for (auto& kv : a.covers) SDL_FreeSurface(kv.second);
    TRACE("cleanup: covers\n");
    if (a.dl_thread.joinable()) a.dl_thread.join();
    TRACE("cleanup: dl join\n");
    if (a.load_thread.joinable()) a.load_thread.join();
    TRACE("cleanup: load join\n");
    TTF_CloseFont(a.f_brand); TTF_CloseFont(a.f_h1); TTF_CloseFont(a.f_row);
    TTF_CloseFont(a.f_lbl); TTF_CloseFont(a.f_body); TTF_CloseFont(a.f_mono);
    TRACE("cleanup: fonts\n");
    SDL_DestroyRenderer(a.ren);
    TRACE("cleanup: renderer\n");
    SDL_DestroyWindow(a.win);
    TRACE("cleanup: window\n");
    // SDL_Quit() has been observed to segfault here (e.g. under qemu-aarch64
    // with the dummy video driver); everything is torn down already and the
    // process is exiting, so just leave instead.
    _exit(0);
}
