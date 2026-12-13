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
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include <chrono>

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
            else if (k == "card") card = atoi(v.c_str());
            else if (k == "base1") base1 = v;
            else if (k == "base2") base2 = v;
        }
        if (getenv("ROMM_SERVER")) server = getenv("ROMM_SERVER");
        while (server.size() > 1 && server.back() == '/') server.pop_back();
        if (getenv("ROMM_TOKEN"))  token  = getenv("ROMM_TOKEN");
        if (getenv("ROMM_BASE1"))  base1  = getenv("ROMM_BASE1");
        if (getenv("ROMM_BASE2"))  base2  = getenv("ROMM_BASE2");
    }
    void save() const {
        std::ofstream f(path());
        f << "server=" << server << "\n"
          << "token=" << token << "\n"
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
    std::string url_cover;          // external fallback
    bool on_server = true;
};

// ------------------------------------------------------------- romm api ---

class RommClient {
public:
    std::string server;
    std::string token;

    RommClient() { curl_global_init(CURL_GLOBAL_DEFAULT); }
    ~RommClient() { curl_global_cleanup(); }

    static size_t discard(void*, size_t sz, size_t n, void*) { return sz * n; }

    // GET a url, returns body (empty string on transport error).
    bool get(const std::string& url, std::string& out, std::string* err = nullptr,
             long timeout_s = 15) {
        CURL* c = curl_easy_init();
        if (!c) { if (err) *err = "curl init"; return false; }
        std::string body;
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
        if (!token.empty()) {
            std::string h = "Authorization: Bearer " + token;
            hdr = curl_slist_append(hdr, h.c_str());
        }
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, hdr);
        CURLcode rc = curl_easy_perform(c);
        long http = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http);
        TRACE("get %s -> rc=%d http=%ld body=%zu\n", url.c_str(), (int)rc, http, body.size());
        curl_slist_free_all(hdr);
        curl_easy_cleanup(c);
        if (rc != CURLE_OK) {
            if (err) *err = curl_easy_strerror(rc);
            return false;
        }
        if (http >= 400) {
            if (err) *err = "HTTP " + std::to_string(http);
            // still return body so caller can inspect error json
        }
        out = std::move(body);
        return http < 400;
    }

    // Download url to a temp file, reporting progress. Returns http status.
    long download_to(const std::string& url, const std::string& dest,
                     std::atomic<long long>* done, std::atomic<long long>* total,
                     std::string* err = nullptr, long timeout_s = 0) {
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
        struct ProgCtx { std::atomic<long long>* done; std::atomic<long long>* total; } pctx{done, total};
        curl_easy_setopt(c, CURLOPT_XFERINFODATA, &pctx);
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION,
            +[](void* clientp, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t) -> int {
                auto* pc = static_cast<ProgCtx*>(clientp);
                if (pc->done) pc->done->store((long long)dlnow);
                if (pc->total && dltotal > 0) pc->total->store((long long)dltotal);
                return 0;
            });
        std::string hdr_auth = "Authorization: Bearer " + token;
        struct curl_slist* hdr = curl_slist_append(nullptr, hdr_auth.c_str());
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
        return http;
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

    bool fetch_roms(long platform_id, std::vector<Rom>& out, std::string& err) {
        out.clear();
        long offset = 0;
        const long page = 500;
        long total = 0;
        do {
            std::ostringstream u;
            u << server << "/api/roms?platform_ids=" << platform_id
              << "&limit=" << page << "&offset=" << offset
              << "&order_by=name_sort_key&order_dir=asc&with_total=true";
            std::string body;
            if (!get(u.str(), body, &err, 30)) return false;
            mj::Value v;
            try { v = mj::parse(body); } catch (const std::exception& e) { err = e.what(); return false; }
            total = (long)v.get_i64("total", 0);
            const mj::Array* items = v.get_arr("items");
            if (!items) break;
            for (const auto& rv : *items) {
                Rom r;
                r.id = rv.get_i64("id");
                r.platform_id = platform_id;
                r.name = rv.get_str("name", rv.get_str("fs_name", "?"));
                r.fs_name = rv.get_str("fs_name");
                r.fs_path = rv.get_str("fs_path");
                r.platform_fs_slug = rv.get_str("platform_fs_slug");
                r.size = rv.get_i64("fs_size_bytes");
                r.cover_small_path = rv.get_str("path_cover_small");
                // strip ?ts=... query
                auto q = r.cover_small_path.find('?');
                if (q != std::string::npos) r.cover_small_path = r.cover_small_path.substr(0, q);
                r.url_cover = rv.get_str("url_cover");
                r.on_server = rv.get_bool("has_file_on_disk", true);
                if (r.id) out.push_back(r);
            }
            offset += (long)items->size();
        } while (offset < total && offset > 0);
        std::sort(out.begin(), out.end(), [](const Rom& a, const Rom& b) {
            return lower(a.name) < lower(b.name);
        });
        return true;
    }
};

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

    // settings
    int settings_sel = 0;
    std::string kb_field;             // which config field the keyboard edits
    std::string kb_value;

    DLState dl;
    std::thread dl_thread;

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
    }

    void refresh_roms() {
        if (platforms.empty()) return;
        const Platform& p = platforms[plat_sel];
        std::string err;
        status_line = "Loading " + p.name + "...";
        all_roms.clear();
        if (!api.fetch_roms(p.id, all_roms, err)) {
            status_line = "";
            error_msg = "Could not load roms:\n" + err;
            screen = Screen::Error;
            return;
        }
        apply_filter();
        status_line = "";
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

    void preload_covers(const std::vector<Rom>& page) {
        if (cover_fetching) return;
        cover_fetching = true;
        std::thread([this, page]() {
            for (const auto& r : page) {
                if (get_cover(r.id)) continue;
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
                long rc = api.download_to(url, cache_path, &cdone, &ctotal, &err, 10);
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
            long rc = api.download_to(url, zip, &dl.done, &dl.total, &err, 0);
            if (rc != 200) {
                dl.error = err.empty() ? ("download failed (" + std::to_string(rc) + ")") : err;
                dl.phase = 4; dl.active = false;
                remove(zip.c_str());
                return;
            }
            if (dl.cancel) { dl.phase = 0; dl.active = false; remove(zip.c_str()); return; }
            // extract
            dl.phase = 2;
            FILE* f = fopen(zip.c_str(), "rb");
            if (!f) { dl.error = "cannot open zip"; dl.phase = 4; dl.active = false; return; }
            long fsize = 0; fseek(f, 0, SEEK_END); fsize = ftell(f); fseek(f, 0, SEEK_SET);
            auto entries = mini_zip::read_central(f, fsize);
            bool ok = mini_zip::extract_all(f, entries, [&](const std::string& name, const uint8_t* data, size_t len) {
                // zip entries look like "roms/<fs_slug>/<file>"; strip leading "roms/"
                std::string rel = name;
                if (rel.rfind("roms/", 0) == 0) rel = rel.substr(5);
                std::string out = join(base, rel);
                mkdirs(std::filesystem::path(out).parent_path().string());
                FILE* o = fopen(out.c_str(), "wb");
                if (!o) return false;
                fwrite(data, 1, len, o);
                fclose(o);
                return true;
            });
            fclose(f);
            remove(zip.c_str());
            if (!ok) { dl.error = "extract failed"; dl.phase = 4; }
            else { dl.phase = 3; dl.rom_name = r.name + "  -  saved"; }
            dl.active = false;
        });
    }

    void cancel_download() {
        if (dl.active && dl.phase == 1) dl.cancel = true;
    }
};

static App g_app;

// ---------------------------------------------------------------- render ---

static const SDL_Color C_BG      { 16, 18, 28, 255 };
static const SDL_Color C_PANEL   { 32, 36, 52, 255 };
static const SDL_Color C_HI      { 70, 130, 240, 255 };
static const SDL_Color C_TEXT    { 230, 232, 240, 255 };
static const SDL_Color C_DIM     { 140, 145, 160, 255 };
static const SDL_Color C_OK      { 90, 200, 110, 255 };
static const SDL_Color C_WARN    { 240, 180, 60, 255 };
static const SDL_Color C_ERR     { 235, 90, 80, 255 };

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
    if (!f) return nullptr;
    SDL_Surface* surf = TTF_RenderUTF8_Blended(f, s.c_str(), c);
    if (!surf) return nullptr;
    SDL_Texture* t = SDL_CreateTextureFromSurface(r, surf);
    SDL_FreeSurface(surf);
    return t;
}

static void draw_text(SDL_Renderer* r, TTF_Font* f, const std::string& s, int x, int y,
                      const SDL_Color& c, int* out_w = nullptr, bool clip_w = 0) {
    if (s.empty() || !f) return;
    // crude ellipsis when clip_w given
    std::string show = s;
    if (clip_w > 0) {
        int w = 0;
        while (TTF_SizeUTF8(f, show.c_str(), &w, nullptr) == 0 && w > clip_w && show.size() > 1)
            show.erase(show.size() - 2);
        if (show.size() < s.size()) show += "...";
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
        a.settings_sel = std::max(0, std::min(4, a.settings_sel + dy));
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
    a.f_title = TTF_OpenFont(join(fontdir, "Exo2-SemiBold.ttf").c_str(), 24);
    a.f_body  = TTF_OpenFont(join(fontdir, "Exo2-Regular.ttf").c_str(), 17);
    a.f_small = TTF_OpenFont(join(fontdir, "Exo2-Regular.ttf").c_str(), 13);
    TRACE("fonts: title=%p body=%p small=%p err=%s\n", (void*)a.f_title, (void*)a.f_body, (void*)a.f_small, TTF_GetError());
    if (!a.f_body) { // fall back to anything
        a.f_body = TTF_OpenFont("/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", 17);
        a.f_title = a.f_body; a.f_small = a.f_body;
    }

    a.refresh_platforms();

    SDL_GameController* pad = nullptr;
    auto pump = [&](InputEdge& e, bool first) {
        e = {};
        SDL_Event ev;
        PadState cur{};
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) { exit(0); }
            if (ev.type == SDL_CONTROLLERDEVICEADDED && !pad) {
                pad = SDL_GameControllerOpen(ev.cdevice.which);
            }
            if (ev.type == SDL_CONTROLLERBUTTONDOWN || ev.type == SDL_CONTROLLERBUTTONDOWN) {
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
            else if (a.kb_field == "token") a.cfg.token = a.kb_value;
            a.api.server = a.cfg.server;
            a.api.token = a.cfg.token;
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
            if (now - last < 33) { SDL_Delay(1); pump(e, false); continue; }
        }
        last = now;

        pump(e, first);
        first = false;

        // global: cancel download with select
        if (e.select) a.cancel_download();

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
            if (e.dpad_up) move_sel(0, -1, ROM_COLS);
            if (e.dpad_down) move_sel(0, 1, ROM_COLS);
            if (e.dpad_left) move_sel(-1, 0, ROM_COLS);
            if (e.dpad_right) move_sel(1, 0, ROM_COLS);
            if (e.l) page_roms(-1);
            if (e.rr) page_roms(1);
            if (e.x) { a.hide_downloaded = !a.hide_downloaded; a.apply_filter(); }
            if (e.y && !a.roms.empty()) { // search
                a.kb_field = "search"; a.kb_value = a.search_term;
                kb_x = kb_y = 0;
                a.prev_screen = Screen::Roms;
                a.screen = Screen::Keyboard;
            }
            if (e.b) { a.screen = Screen::Platforms; a.search_term.clear(); }
            if (e.a && !a.roms.empty()) {
                const Rom& r = a.roms[a.rom_sel];
                if (!a.is_downloaded(r)) a.start_download(r);
            }
            // preload covers for visible page
            long start = a.rom_page * ROM_PAGE;
            std::vector<Rom> page;
            for (long i = start; i < std::min((long)a.roms.size(), start + ROM_PAGE); i++) page.push_back(a.roms[i]);
            a.preload_covers(page);
            break;
        }
        case Screen::Settings: {
            if (e.dpad_up) move_sel(0, -1, 1);
            if (e.dpad_down) move_sel(0, 1, 1);
            if (e.a) {
                switch (a.settings_sel) {
                    case 0: a.kb_field = "server"; a.kb_value = a.cfg.server; kb_x = kb_y = 0; a.prev_screen = Screen::Settings; a.screen = Screen::Keyboard; break;
                    case 1: a.kb_field = "token"; a.kb_value = a.cfg.token; kb_x = kb_y = 0; a.prev_screen = Screen::Settings; a.screen = Screen::Keyboard; break;
                    case 2: a.cfg.card = a.cfg.card == 1 ? 2 : 1; a.cfg.save(); break;
                    case 3: a.hide_downloaded = false; a.search_term.clear(); a.refresh_platforms(); break;
                    case 4: running = false; break;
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

        // ---- draw ----
        fill(a.ren, C_BG, 0, 0, a.W, a.H);
        switch (a.screen) {
        case Screen::Platforms: {
            draw_text(a.ren, a.f_title, "RomM - Platforms", 16, 10, C_TEXT);
            draw_text(a.ren, a.f_small, a.cfg.server + "   card: SD" + std::to_string(a.cfg.card),
                      a.W - 16 - 380, 22, C_DIM);
            int y0 = 46;
            const int cw = (a.W - 24) / PLAT_COLS, ch = 118;
            for (size_t i = 0; i < a.platforms.size(); i++) {
                int col = i % PLAT_COLS, row = i / PLAT_COLS;
                int x = 12 + col * cw + 4, y = y0 + row * (ch + 6);
                if (y > a.H) break;
                bool sel = ((int)i == a.plat_sel);
                fill(a.ren, sel ? C_HI : C_PANEL, x, y, cw - 8, ch);
                if (sel) box(a.ren, C_TEXT, x, y, cw - 8, ch);
                const Platform& p = a.platforms[i];
                // platform name (wrapped, clipped)
                draw_text(a.ren, a.f_small, p.name, x + 8, y + 10, sel ? C_TEXT : C_DIM, nullptr, cw - 24);
                char cnt[32]; snprintf(cnt, sizeof cnt, "%ld roms", p.rom_count);
                draw_text(a.ren, a.f_small, cnt, x + 8, y + ch - 28, sel ? C_TEXT : C_WARN);
            }
            if (a.platforms.empty())
                draw_text_center(a.ren, a.f_body, a.status_line.empty() ? "No platforms" : a.status_line, a.W / 2, a.H / 2, C_DIM);
            draw_text(a.ren, a.f_small, "A: open   X: refresh   Y: settings", 16, a.H - 24, C_DIM);
            break;
        }
        case Screen::Roms: {
            const Platform& p = a.platforms[a.plat_sel];
            draw_text(a.ren, a.f_title, p.name, 16, 8, C_TEXT, nullptr, 400);
            long pages = std::max(1L, (long)((a.roms.size() + ROM_PAGE - 1) / ROM_PAGE));
            char pg[64]; snprintf(pg, sizeof pg, "%ld/%ld  (%zu)", a.rom_page + 1, pages, a.roms.size());
            draw_text(a.ren, a.f_small, pg, a.W - 160, 16, C_DIM);
            if (!a.search_term.empty())
                draw_text(a.ren, a.f_small, "search: " + a.search_term, 300, 16, C_WARN);

            const int cw = (a.W - 20) / ROM_COLS;
            const int chh = (a.H - 46 - 66) / ROM_ROWS;
            long start = a.rom_page * ROM_PAGE;
            for (int i = 0; i < ROM_PAGE; i++) {
                long idx = start + i;
                if (idx >= (long)a.roms.size()) break;
                const Rom& r = a.roms[idx];
                int col = i % ROM_COLS, row = i / ROM_COLS;
                int x = 10 + col * cw + 3, y = 46 + row * chh;
                bool sel = ((int)idx == a.rom_sel);
                // cover cell
                SDL_Surface* cov = a.get_cover(r.id);
                if (cov) {
                    SDL_Texture* t = SDL_CreateTextureFromSurface(a.ren, cov);
                    int tw, th; SDL_QueryTexture(t, nullptr, nullptr, &tw, nullptr); SDL_QueryTexture(t, nullptr, nullptr, nullptr, &th);
                    // fit into cell preserving aspect
                    int bw = cw - 14, bh = chh - 40;
                    float s = std::min((float)bw / tw, (float)bh / th);
                    int dw = tw * s, dh = th * s;
                    SDL_Rect cr{x + 7 + (bw - dw) / 2, y + 6 + (bh - dh) / 2, dw, dh};
                    SDL_RenderCopy(a.ren, t, nullptr, &cr);
                    SDL_DestroyTexture(t);
                } else {
                    fill(a.ren, C_PANEL, x + 7, y + 6, cw - 14, chh - 40);
                    box(a.ren, C_DIM, x + 7, y + 6, cw - 14, chh - 40);
                    draw_text_center(a.ren, a.f_small, "?", x + 7 + (cw - 14) / 2, y + (chh - 40) / 2, C_DIM);
                }
                if (sel) box(a.ren, C_HI, x, y, cw - 6, chh - 4);
                // name + status
                bool dl_ok = a.is_downloaded(r);
                draw_text(a.ren, a.f_small, r.name, x + 6, y + chh - 32, sel ? C_TEXT : C_DIM, nullptr, cw - 30);
                if (dl_ok) draw_text(a.ren, a.f_small, "[OK]", x + cw - 40, y + chh - 32, C_OK);
            }
            // footer
            fill(a.ren, C_PANEL, 0, a.H - 58, a.W, 58);
            if (!a.roms.empty()) {
                const Rom& r = a.roms[a.rom_sel];
                char info[256];
                snprintf(info, sizeof info, "%s   %s%s", r.name.c_str(),
                         human_size(r.size).c_str(), a.is_downloaded(r) ? "   downloaded" : "");
                draw_text(a.ren, a.f_small, info, 12, a.H - 52, C_TEXT, nullptr, a.W - 24);
                std::string dest = a.dest_file(r);
                draw_text(a.ren, a.f_small, dest, 12, a.H - 32, C_DIM, nullptr, a.W - 24);
            }
            draw_text(a.ren, a.f_small, "A: download  L/R: page  X: hide owned  Y: search  B: back",
                      12, a.H - 14, C_WARN);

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
            const char* labels[] = {"Server URL", "API token", "Roms storage", "Reconnect", "Exit"};
            std::string tok = a.cfg.token;
            if (tok.size() > 14) tok = tok.substr(0, 10) + "..." + tok.substr(tok.size() - 4);
            std::vector<std::string> values = {
                a.cfg.server,
                tok,
                std::string(a.cfg.card == 1 ? "SD1  " + a.cfg.base1 : "SD2  " + a.cfg.base2),
                "reload platforms from server",
                "quit app"
            };
            for (int i = 0; i < 5; i++) {
                int y = 56 + i * 64;
                bool sel = i == a.settings_sel;
                fill(a.ren, sel ? C_HI : C_PANEL, 16, y, a.W - 32, 56);
                if (sel) box(a.ren, C_TEXT, 16, y, a.W - 32, 56);
                draw_text(a.ren, a.f_body, labels[i], 28, y + 6, C_TEXT);
                draw_text(a.ren, a.f_small, values[i], 28, y + 32, sel ? C_TEXT : C_DIM, nullptr, a.W - 60);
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
        if (!a.status_line.empty() && a.screen != Screen::Platforms) {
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
    TTF_CloseFont(a.f_title); TTF_CloseFont(a.f_body); TTF_CloseFont(a.f_small);
    TRACE("cleanup: fonts\n");
    SDL_DestroyRenderer(a.ren);
    TRACE("cleanup: renderer\n");
    SDL_DestroyWindow(a.win);
    TRACE("cleanup: window\n");
    SDL_Quit();
    TRACE("cleanup: done\n");
    return 0;
}
