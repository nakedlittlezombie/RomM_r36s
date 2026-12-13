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
#include <sys/stat.h>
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
    std::string server = "http://192.168.6.134";
    std::string token  = "rmm_7bcca5fdbf6434ac940c4c3d7718556dd65a72b123c3b5453a16d0268c2846af";
    std::string username;               // user auth: when set (with password) a JWT
    std::string password;               // is fetched from the server instead of `token`
    int card = 1;                       // 1 = /roms, 2 = /roms2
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
            std::string form = "grant_type=password&username=" + urlenc(username)
                             + "&password=" + urlenc(password);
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
            TRACE("login %s -> rc=%d http=%ld body=%s\n", path, (int)rc, http, body.c_str());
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
    TTF_Font *f_title = nullptr, *f_body = nullptr, *f_small = nullptr;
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

// ThemeGallery-style palette (dark navy + flat accents)
static const SDL_Color C_BG      { 11, 20, 36, 255 };   // #0b1424
static const SDL_Color C_HDR     { 17, 29, 53, 255 };
static const SDL_Color C_PANEL   { 22, 37, 65, 255 };   // #162541
static const SDL_Color C_PANEL2  { 31, 50, 86, 255 };
static const SDL_Color C_HI      { 52, 152, 219, 255 }; // #3498db
static const SDL_Color C_TEXT    { 200, 210, 230, 255 }; // #c8d2e6
static const SDL_Color C_DIM     { 125, 139, 171, 255 };
static const SDL_Color C_OK      { 46, 204, 113, 255 }; // #2ecc71
static const SDL_Color C_WARN    { 241, 196, 15, 255 }; // #f1c40f
static const SDL_Color C_ERR     { 231, 76, 60, 255 };  // #e74c3c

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

static void draw_progress(SDL_Renderer* r, int x, int y, int w, int h, float frac, const SDL_Color& fg) {
    fill(r, C_PANEL, x, y, w, h);
    box(r, C_DIM, x, y, w, h);
    fill(r, fg, x + 2, y + 2, (int)((w - 4) * std::min(1.0f, std::max(0.0f, frac))), h - 4);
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

static const int ROM_COLS = 5, ROM_ROWS = 2;
static const int ROM_PAGE = ROM_COLS * ROM_ROWS;
static const int PLAT_COLS = 4;
static const int LIST_ROW_H = 26;

// Wrap text to roughly max_chars per line on word boundaries (for the
// rom detail panel). Newlines/tabs are treated as spaces.
static std::vector<std::string> wrap_text(const std::string& s, int max_chars) {
    std::vector<std::string> out;
    std::istringstream iss(s);
    std::string word, line;
    while (iss >> word) {
        if (line.empty()) line = word;
        else if ((int)line.size() + 1 + (int)word.size() <= max_chars) line += " " + word;
        else { out.push_back(line); line = word; }
        if (out.size() > 80) break;   // safety cap on huge descriptions
    }
    if (!line.empty()) out.push_back(line);
    return out;
}

static void page_roms(int dir) {
    long pages = std::max(1L, (long)((g_app.roms.size() + ROM_PAGE - 1) / ROM_PAGE));
    g_app.rom_page = std::max(0L, std::min(g_app.rom_page + dir, pages - 1));
    g_app.rom_sel = (int)(g_app.rom_page * ROM_PAGE);
}

static void move_sel(int dx, int dy, int cols) {
    App& a = g_app;
    if (a.screen == Screen::Platforms) {
        int rows = (int)((a.platforms.size() + PLAT_COLS - 1) / PLAT_COLS);
        if (rows == 0) return;
        int col = a.plat_sel % PLAT_COLS, row = a.plat_sel / PLAT_COLS;
        col = std::max(0, std::min(PLAT_COLS - 1, col + dx));
        row = std::max(0, std::min(rows - 1, row + dy));
        a.plat_sel = std::min(row * PLAT_COLS + col, (int)a.platforms.size() - 1);
    } else if (a.screen == Screen::Roms) {
        if ((int)a.roms.size() == 0) return;
        int col = a.rom_sel % ROM_COLS, row = a.rom_sel / ROM_COLS;
        col = std::max(0, std::min(ROM_COLS - 1, col + dx));
        row = std::max(0, std::min(ROM_ROWS - 1, row + dy));
        int ns = std::min(row * ROM_COLS + col, (int)a.roms.size() - 1);
        a.rom_sel = ns;
        long np = (long)(ns / ROM_PAGE);
        if (np != a.rom_page) { a.rom_page = np; }
    } else if (a.screen == Screen::Settings) {
        a.settings_sel = std::max(0, std::min(6, a.settings_sel + dy));
    } else if (a.screen == Screen::Keyboard) {
        // handled in keyboard code
    }
}

int main(int argc, char** argv) {
    App& a = g_app;
    for (int i = 1; i < argc; i++) {
        std::string s = argv[i];
        if (s == "--headless" && !getenv("SDL_VIDEODRIVER")) setenv("SDL_VIDEODRIVER", "dummy", 1);
    }
    a.cfg.load();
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
    a.f_title = TTF_OpenFont(join(fontdir, "Exo2-SemiBold.ttf").c_str(), 30);
    a.f_body  = TTF_OpenFont(join(fontdir, "Exo2-Regular.ttf").c_str(), 21);
    a.f_small = TTF_OpenFont(join(fontdir, "Exo2-Regular.ttf").c_str(), 17);
    TRACE("fonts: title=%p body=%p small=%p err=%s\n", (void*)a.f_title, (void*)a.f_body, (void*)a.f_small, TTF_GetError());
    if (!a.f_body) { // fall back to anything
        a.f_body = TTF_OpenFont("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", 21);
        a.f_title = a.f_body; a.f_small = a.f_body;
    }

    a.refresh_platforms();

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

    // keyboard screen state
    static const char* KB_ROWS[] = {
        "abcdefghijklmnopqrstuvwxyz",
        "0123456789",
        "-_.:/ ?"
    };
    int kb_x = 0, kb_y = 0;

    auto draw_kb = [&](SDL_Renderer* r) {
        fill(r, C_BG, 0, 0, a.W, a.H);
        draw_text(r, a.f_title, "Edit: " + a.kb_field, 20, 14, C_TEXT);
        // value box
        fill(r, C_PANEL, 16, 50, a.W - 32, 40);
        box(r, C_HI, 16, 50, a.W - 32, 40);
        std::string shown = a.kb_value;
        if (shown.size() > 40) shown = "..." + shown.substr(shown.size() - 40);
        draw_text(r, a.f_small, shown, 24, 62, C_TEXT);
        // keys
        int kx = 24, ky = 110;
        int row = 0;
        for (const char* rstr : KB_ROWS) {
            int cx = 24;
            for (const char* c = rstr; *c; c++) {
                bool selrow = (row == kb_y);
                bool sel = selrow && ((int)(c - rstr) == kb_x);
                fill(r, sel ? C_HI : C_PANEL, cx, ky, 44, 44);
                if (sel) box(r, C_TEXT, cx, ky, 44, 44);
                std::string s(1, *c);
                draw_text_center(r, a.f_body, s, cx + 22, ky + 12, sel ? C_TEXT : (selrow ? C_TEXT : C_DIM));
                cx += 50;
            }
            ky += 52;
            row++;
        }
        // action keys
        fill(r, C_PANEL, 24, ky, 90, 44);
        draw_text_center(r, a.f_small, "SPACE", 24 + 45, ky + 14, C_TEXT);
        fill(r, C_PANEL, 124, ky, 90, 44);
        draw_text_center(r, a.f_small, "DEL", 124 + 45, ky + 14, C_WARN);
        fill(r, C_PANEL, 224, ky, 110, 44);
        draw_text_center(r, a.f_small, "DONE", 224 + 55, ky + 14, C_OK);
        int rows_n = 3, cols_max = 26;
        draw_text(r, a.f_small, "A: type   B: done   dpad: move", 24, ky + 56, C_DIM);
        (void)rows_n; (void)cols_max;
    };

    auto handle_kb = [&](InputEdge& e) {
        // keyboard layout has 3 rows; row 2 is shorter
        auto rowlen = [&](int rr) -> int { return rr == 0 ? 26 : (rr == 1 ? 10 : 8); };
        if (e.dpad_left)  { kb_x--; if (kb_x < 0) kb_x = rowlen(kb_y) - 1; }
        if (e.dpad_right) { kb_x = (kb_x + 1) % rowlen(kb_y); }
        if (e.dpad_up)    { kb_y = (kb_y + 2) % 3; kb_x = std::min(kb_x, rowlen(kb_y) - 1); }
        if (e.dpad_down)  { kb_y = (kb_y + 1) % 3; kb_x = std::min(kb_x, rowlen(kb_y) - 1); }
        // action row at bottom (drawn at ky): treat as row 3 when kb_y==3? simpler: keys below
        if (e.dpad_down && kb_y == 2 && e.dpad_down) { /* wrap */ }
        if (e.a) {
            // if selection is beyond row2 we can't easily reach actions; use dedicated keys:
            // pressing dpad_down from row 2 wraps to row 0; actions handled by X (space), Y (del), Start (done)
        }
        if (e.x) { a.kb_value += ' '; }
        if (e.y) { if (!a.kb_value.empty()) a.kb_value.pop_back(); }
        if (e.b || e.start) {
            // commit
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
            a.refresh_platforms();
        }
        // typing letters: controller A types the selected char
        if (e.a) {
            const char* rstr = KB_ROWS[kb_y];
            if (kb_x < (int)strlen(rstr)) a.kb_value += rstr[kb_x];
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
        if (e.select) a.cancel_download();
        if (e.start && a.screen != Screen::Keyboard) running = false;

        switch (a.screen) {
        case Screen::Platforms: {
            if (e.dpad_up) move_sel(0, -1, PLAT_COLS);
            if (e.dpad_down) move_sel(0, 1, PLAT_COLS);
            if (e.dpad_left) move_sel(-1, 0, PLAT_COLS);
            if (e.dpad_right) move_sel(1, 0, PLAT_COLS);
            if (e.a && !a.platforms.empty()) { a.screen = Screen::Roms; a.refresh_roms(); }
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
                if (e.dpad_left || e.l)   a.rom_sel = std::max(0, a.rom_sel - 10);
                if (e.dpad_right || e.rr) a.rom_sel = std::min((int)a.roms.size() - 1, a.rom_sel + 10);
                if (e.x) { a.hide_downloaded = !a.hide_downloaded; a.apply_filter(); }
                if (e.y) { // search
                    a.kb_field = "search"; a.kb_value = a.search_term;
                    kb_x = kb_y = 0;
                    a.prev_screen = Screen::Roms;
                    a.screen = Screen::Keyboard;
                }
                if (e.a) {
                    const Rom& r = a.roms[a.rom_sel];
                    if (!a.is_downloaded(r)) a.start_download(r);
                }
                // preload cover for the selected rom (+2 ahead); deduped
                std::vector<Rom> need;
                for (int d = 0; d < 3; d++) {
                    long idx = a.rom_sel + d;
                    if (idx < (long)a.roms.size()) need.push_back(a.roms[idx]);
                }
                a.preload_covers(need);
            }
            if (e.b) { a.screen = Screen::Platforms; a.search_term.clear(); a.load_cancel = true; }
            break;
        }
        case Screen::Settings: {
            if (e.dpad_up) move_sel(0, -1, 1);
            if (e.dpad_down) move_sel(0, 1, 1);
            // left/right also flips the storage card row
            if ((e.dpad_left || e.dpad_right) && a.settings_sel == 4) {
                a.cfg.card = a.cfg.card == 1 ? 2 : 1; TRACE("settings: card -> %d\n", a.cfg.card);
                a.cfg.save();
            }
            if (e.a) {
                switch (a.settings_sel) {
                    case 0: a.kb_field = "server"; a.kb_value = a.cfg.server; kb_x = kb_y = 0; a.prev_screen = Screen::Settings; a.screen = Screen::Keyboard; break;
                    case 1: a.kb_field = "username"; a.kb_value = a.cfg.username; kb_x = kb_y = 0; a.prev_screen = Screen::Settings; a.screen = Screen::Keyboard; break;
                    case 2: a.kb_field = "password"; a.kb_value = a.cfg.password; kb_x = kb_y = 0; a.prev_screen = Screen::Settings; a.screen = Screen::Keyboard; break;
                    case 3: a.kb_field = "token"; a.kb_value = a.cfg.token; kb_x = kb_y = 0; a.prev_screen = Screen::Settings; a.screen = Screen::Keyboard; break;
                    case 4: a.cfg.card = a.cfg.card == 1 ? 2 : 1; a.cfg.save(); break;
                    case 5: a.hide_downloaded = false; a.search_term.clear(); a.api.invalidate_auth(); a.refresh_platforms(); break;
                    case 6: running = false; break;
                }
            }
            if (e.b) { a.cfg.save(); a.screen = Screen::Platforms; }
            break;
        }
        case Screen::Keyboard: {
            handle_kb(e);
            break;
        }
        case Screen::Error: {
            if (e.a || e.b) { a.screen = a.platforms.empty() ? Screen::Platforms : Screen::Settings; a.error_msg.clear(); }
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
        fill(a.ren, C_BG, 0, 0, a.W, a.H);
        switch (a.screen) {
        case Screen::Platforms: {
            // header bar
            fill(a.ren, C_HDR, 0, 0, a.W, 42);
            fill(a.ren, C_HI, 0, 42, a.W, 2);
            draw_text(a.ren, a.f_title, "RomM", 14, 6, C_TEXT);
            draw_text(a.ren, a.f_small, "card: SD" + std::to_string(a.cfg.card), a.W - 150, 13, C_DIM);
            int y0 = 52;
            const int cw = (a.W - 24) / PLAT_COLS;
            // tile height sized so exactly 4 whole rows fit above the 26px
            // footer (with a fixed ch=112 the 4th row was always cut in half)
            const int ch = std::max(60, (a.H - 26 - y0 - 18) / 4);
            const int pitch = ch + 6;
            // scroll the grid so the selected tile is always fully visible
            const int vis_rows = std::max(1, (a.H - 26 - y0 + 6) / pitch);
            const int total_rows = (int)((a.platforms.size() + PLAT_COLS - 1) / PLAT_COLS);
            const int first_row = std::max(0, std::min(a.plat_sel / PLAT_COLS - vis_rows + 1,
                                                       std::max(0, total_rows - vis_rows)));
            for (size_t i = 0; i < a.platforms.size(); i++) {
                int col = i % PLAT_COLS, row = (int)i / PLAT_COLS - first_row;
                if (row < 0) continue;
                if (row >= vis_rows) break;
                int x = 12 + col * cw + 4, y = y0 + row * pitch;
                bool sel = ((int)i == a.plat_sel);
                fill(a.ren, sel ? C_PANEL2 : C_PANEL, x, y, cw - 8, ch);
                if (sel) { box(a.ren, C_HI, x, y, cw - 8, ch); box(a.ren, C_HI, x + 1, y + 1, cw - 10, ch - 2); }
                const Platform& p = a.platforms[i];
                // platform logo graphic, fitted into the tile
                SDL_Surface* logo = a.get_logo(!p.fs_slug.empty() ? p.fs_slug : p.slug);
                if (logo) {
                    int bw = cw - 32, bh = ch - 46;
                    int lw = logo->w, lh = logo->h;
                    if (lw > 0 && lh > 0) {
                        int s = std::min(bw * 256 / lw, bh * 256 / lh);   // scaled by 256
                        int dw = lw * s / 256, dh = lh * s / 256;
                        SDL_Texture* t = SDL_CreateTextureFromSurface(a.ren, logo);
                        SDL_Rect dst{x + (cw - 8 - dw) / 2, y + 6 + (bh - dh) / 2, dw, dh};
                        SDL_RenderCopy(a.ren, t, nullptr, &dst);
                        SDL_DestroyTexture(t);
                    }
                } else {
                    // fallback: initials block
                    std::string ini;
                    for (char c : p.name) if (isalpha((unsigned char)c)) ini += (char)toupper((unsigned char)c);
                    if (ini.size() > 2) ini = ini.substr(0, 2);
                    if (ini.empty()) ini = "??";
                    int bx = x + (cw - 8) / 2 - 26, by = y + 8;
                    fill(a.ren, sel ? C_HI : C_PANEL2, bx, by, 52, 52);
                    draw_text(a.ren, a.f_title, ini, bx + 8, by + 9, C_TEXT);
                }
                // name (clipped) + rom count
                draw_text(a.ren, a.f_small, p.name, x + 6, y + ch - 34, sel ? C_TEXT : C_DIM, nullptr, cw - 20);
                char cnt[32]; snprintf(cnt, sizeof cnt, "%ld roms", p.rom_count);
                draw_text(a.ren, a.f_small, cnt, x + 6, y + ch - 17, sel ? C_OK : C_WARN);
            }
            if (a.platforms.empty())
                draw_text_center(a.ren, a.f_body, a.status_line.empty() ? "No platforms" : a.status_line, a.W / 2, a.H / 2, C_DIM);
            fill(a.ren, C_HDR, 0, a.H - 26, a.W, 26);
            draw_text(a.ren, a.f_small, "A: open   X: refresh   Y: settings   Start: quit", 14, a.H - 21, C_DIM);
            break;
        }
        case Screen::Roms: {
            const Platform& p = a.platforms[a.plat_sel];
            // header
            fill(a.ren, C_HDR, 0, 0, a.W, 42);
            fill(a.ren, C_HI, 0, 42, a.W, 2);
            draw_text(a.ren, a.f_title, p.name, 14, 6, C_TEXT, nullptr, 380);
            char pg[64];
            snprintf(pg, sizeof pg, "%d/%zu", a.rom_sel + 1, a.roms.size());
            draw_text(a.ren, a.f_small, pg, a.W - 110, 13, C_DIM);
            if (a.roms.empty()) {
                bool ld = a.loading.load();
                draw_text_center(a.ren, a.f_body,
                                 ld ? ("Loading " + p.name + "...") : "No roms",
                                 a.W / 2, a.H / 2, ld ? C_TEXT : C_DIM);
            }

            const int top = 46, bot = a.H - 30;
            const int list_x = 8, list_w = 348;
            const int panel_x = list_x + list_w + 8, panel_w = a.W - panel_x - 8;
            fill(a.ren, C_HDR, 0, bot, a.W, 30);

            if (a.loading.load() && a.roms.empty()) {
                fill(a.ren, C_BG, 0, top, a.W, bot - top);
                draw_text_center(a.ren, a.f_body, "Loading " + p.name + "...", a.W / 2, a.H / 2 - 44, C_TEXT);
                long cur = a.api.prog_cur.load(), tot = a.api.prog_tot.load();
                if (tot > 0) {
                    char pr[96]; snprintf(pr, sizeof pr, "%ld / %ld", cur, tot);
                    draw_text_center(a.ren, a.f_small, pr, a.W / 2, a.H / 2 - 10, C_WARN);
                    draw_progress(a.ren, a.W / 2 - 120, a.H / 2 + 14, 240, 14,
                                  (float)cur / (float)tot, C_HI);
                }
                draw_text_center(a.ren, a.f_small, "B: back", a.W / 2, a.H / 2 + 44, C_DIM);
                break;
            }

            if (a.roms.empty()) {
                draw_text_center(a.ren, a.f_body,
                                 a.status_line.empty() ? "No roms" : a.status_line,
                                 a.W / 2, a.H / 2, C_DIM);
                draw_text(a.ren, a.f_small, "X: hide owned  Y: search  B: back", 12, a.H - 24, C_WARN);
                break;
            }

            // ---- left: scrollable rom-name list --------------------------
            const int vis = (bot - top) / LIST_ROW_H;
            int first = a.rom_sel;
            if (first >= vis) first -= vis / 2;
            first = std::max(0, std::min(first, (int)a.roms.size() - vis));
            for (int i = 0; i < vis; i++) {
                long idx = first + i;
                if (idx >= (long)a.roms.size()) break;
                const Rom& r = a.roms[idx];
                int y = top + i * LIST_ROW_H;
                bool sel = ((int)idx == a.rom_sel);
                if (sel) {
                    fill(a.ren, C_PANEL2, list_x, y, list_w, LIST_ROW_H - 2);
                    box(a.ren, C_HI, list_x, y, list_w, LIST_ROW_H - 2);
                } else if (i % 2) {
                    fill(a.ren, C_PANEL, list_x, y, list_w, LIST_ROW_H - 2);
                }
                draw_text(a.ren, a.f_small, r.name, list_x + 8, y + 3,
                          sel ? C_TEXT : C_DIM, nullptr, list_w - 58);
                if (a.is_downloaded(r))
                    draw_text(a.ren, a.f_small, "OK", list_x + list_w - 40, y + 3, C_OK);
            }

            // ---- right: detail panel (platform logo, cover, name, description) ----
            const Rom& r = a.roms[a.rom_sel];
            fill(a.ren, C_PANEL, panel_x, top, panel_w, bot - top);
            int cx = panel_x + 8, cy = top + 8, cwid = panel_w - 16, chei = 164;
            // platform logo at the top of the panel, filling its width
            // (aspect preserved; capped in height so the cover still fits)
            SDL_Surface* plogo = a.get_logo(!p.fs_slug.empty() ? p.fs_slug : p.slug);
            if (plogo && plogo->w > 0 && plogo->h > 0) {
                const int LMAXH = 72;
                float ls = std::min((float)cwid / plogo->w, (float)LMAXH / plogo->h);
                int ldw = (int)(plogo->w * ls), ldh = (int)(plogo->h * ls);
                SDL_Texture* lt = SDL_CreateTextureFromSurface(a.ren, plogo);
                if (lt) {
                    SDL_Rect lr{cx + (cwid - ldw) / 2, cy, ldw, ldh};
                    SDL_RenderCopy(a.ren, lt, nullptr, &lr);
                    SDL_DestroyTexture(lt);
                }
                cy += ldh + 8;
                chei = std::max(60, bot - 160 - cy);
            }
            SDL_Surface* cov = a.get_cover(r.id);
            if (cov) {
                SDL_Texture* t = SDL_CreateTextureFromSurface(a.ren, cov);
                int tw, th;
                SDL_QueryTexture(t, nullptr, nullptr, &tw, nullptr);
                SDL_QueryTexture(t, nullptr, nullptr, nullptr, &th);
                float s = std::min((float)cwid / tw, (float)chei / th);
                int dw = (int)(tw * s), dh = (int)(th * s);
                SDL_Rect cr{cx + (cwid - dw) / 2, cy + (chei - dh) / 2, dw, dh};
                SDL_RenderCopy(a.ren, t, nullptr, &cr);
                SDL_DestroyTexture(t);
            } else {
                fill(a.ren, C_BG, cx, cy, cwid, chei);
                box(a.ren, C_DIM, cx, cy, cwid, chei);
                draw_text_center(a.ren, a.f_small, "no cover", cx + cwid / 2, cy + chei / 2, C_DIM);
            }
            int ty = cy + chei + 6;
            auto nm_lines = wrap_text(r.name, 22);
            for (size_t i = 0; i < nm_lines.size() && i < 2 && ty < bot - 90; i++) {
                draw_text(a.ren, a.f_body, nm_lines[i], cx, ty, C_TEXT, nullptr, cwid);
                ty += 25;
            }
            char meta[128];
            snprintf(meta, sizeof meta, "%s%s", human_size(r.size).c_str(),
                     a.is_downloaded(r) ? "   downloaded" : "");
            draw_text(a.ren, a.f_small, meta, cx, ty,
                      a.is_downloaded(r) ? C_OK : C_DIM, nullptr, cwid);
            ty += 20;
            std::string desc = r.summary.empty() ? std::string("No description available.") : r.summary;
            for (const auto& ln : wrap_text(desc, 32)) {
                if (ty > bot - 16) break;
                draw_text(a.ren, a.f_small, ln, cx, ty, C_DIM, nullptr, cwid);
                ty += 18;
            }

            draw_text(a.ren, a.f_small,
                      a.search_term.empty()
                          ? "A: download  X: hide owned  Y: search  B: back"
                          : ("search: " + a.search_term + "   B: back"),
                      12, a.H - 24, C_WARN, nullptr, a.W - 24);

            // download overlay
            if (a.dl.phase != 0 && a.dl.phase != 3) {
                int ox = 60, oy = a.H / 2 - 60, ow = a.W - 120, oh = 120;
                fill(a.ren, C_PANEL, ox, oy, ow, oh);
                box(a.ren, C_HI, ox, oy, ow, oh);
                draw_text(a.ren, a.f_body, a.dl.rom_name, ox + 16, oy + 12, C_TEXT, nullptr, ow - 32);
                int ph = a.dl.phase.load();
                if (ph == 1) {
                    float frac = a.dl.total > 0 ? (float)a.dl.done / (float)a.dl.total : 0.f;
                    char pct[64];
                    snprintf(pct, sizeof pct, "%s / %s  (%d%%)", human_size(a.dl.done).c_str(),
                             human_size(a.dl.total).c_str(), (int)(frac * 100));
                    draw_progress(a.ren, ox + 16, oy + 48, ow - 32, 22, frac, C_HI);
                    draw_text(a.ren, a.f_small, pct, ox + 16, oy + 78, C_TEXT);
                    draw_text(a.ren, a.f_small, "SELECT: cancel", ox + 16, oy + 96, C_DIM);
                } else if (ph == 2) {
                    draw_text(a.ren, a.f_body, "Extracting...", ox + 16, oy + 56, C_TEXT);
                } else if (ph == 4) {
                    draw_text(a.ren, a.f_small, "Error: " + a.dl.error, ox + 16, oy + 56, C_ERR, nullptr, ow - 32);
                    draw_text(a.ren, a.f_small, "A/B: dismiss", ox + 16, oy + 90, C_DIM);
                    if (e.a || e.b) a.dl.phase = 0;
                }
            } else if (a.dl.phase == 3) {
                int ox = 60, oy = a.H / 2 - 40, ow = a.W - 120, oh = 80;
                fill(a.ren, C_PANEL, ox, oy, ow, oh);
                box(a.ren, C_OK, ox, oy, ow, oh);
                draw_text(a.ren, a.f_body, a.dl.rom_name, ox + 16, oy + 14, C_OK, nullptr, ow - 32);
                draw_text(a.ren, a.f_small, a.dl.dest_path, ox + 16, oy + 46, C_DIM, nullptr, ow - 32);
                if (e.a || e.b) a.dl.phase = 0;
            }
            break;
        }
        case Screen::Settings: {
            draw_text(a.ren, a.f_title, "Settings", 16, 10, C_TEXT);
            const char* labels[] = {"Server URL", "Username", "Password", "API token", "Roms storage", "Reconnect", "Exit"};
            std::string tok = a.cfg.token;
            if (tok.size() > 14) tok = tok.substr(0, 10) + "..." + tok.substr(tok.size() - 4);
            bool user_auth = !a.cfg.username.empty() && !a.cfg.password.empty();
            std::vector<std::string> values = {
                a.cfg.server,
                a.cfg.username.empty() ? "(empty = use API token)" : a.cfg.username,
                a.cfg.password.empty() ? "(empty)" : std::string(a.cfg.password.size(), '*'),
                tok.empty() ? "(empty)" : tok,
                std::string(a.cfg.card == 1 ? "SD1  " + a.cfg.base1 : "SD2  " + a.cfg.base2),
                std::string("reload platforms (auth: ") + (user_auth ? "user login" : (a.cfg.token.empty() ? "none" : "api token")) + ")",
                "quit app"
            };
            for (int i = 0; i < 7; i++) {
                int y = 46 + i * 50;
                bool sel = i == a.settings_sel;
                fill(a.ren, sel ? C_HI : C_PANEL, 16, y, a.W - 32, 46);
                if (sel) box(a.ren, C_TEXT, 16, y, a.W - 32, 46);
                draw_text(a.ren, a.f_body, labels[i], 28, y + 1, C_TEXT);
                draw_text(a.ren, a.f_small, values[i], 28, y + 25, sel ? C_TEXT : C_DIM, nullptr, a.W - 60);
                (void)labels;
            }
            draw_text(a.ren, a.f_small, "A: select/apply   B: back", 16, a.H - 24, C_DIM);
            break;
        }
        case Screen::Keyboard: {
            draw_kb(a.ren);
            break;
        }
        case Screen::Error: {
            draw_text(a.ren, a.f_title, "Error", 16, 10, C_ERR);
            // wrap error text roughly
            std::vector<std::string> lines;
            std::string line;
            std::istringstream iss(a.error_msg);
            while (std::getline(iss, line)) {
                if (line.size() > 60) {
                    for (size_t i = 0; i < line.size(); i += 58) lines.push_back(line.substr(i, 58));
                } else lines.push_back(line);
            }
            int y = 60;
            for (auto& l : lines) { draw_text(a.ren, a.f_small, l, 20, y, C_TEXT); y += 22; if (y > a.H - 60) break; }
            draw_text(a.ren, a.f_small, "A/B: continue", 20, a.H - 30, C_DIM);
            break;
        }
        }
        // (the Roms screen shows its own loading overlay, so status_line is
        // not drawn there too — that was the doubled "Loading ..." text)
        if (!a.status_line.empty() && a.screen != Screen::Platforms && a.screen != Screen::Roms) {
            draw_text(a.ren, a.f_small, a.status_line, a.W / 2 - 80, a.H / 2 - 8, C_WARN);
        }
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
    TTF_CloseFont(a.f_title); TTF_CloseFont(a.f_body); TTF_CloseFont(a.f_small);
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
