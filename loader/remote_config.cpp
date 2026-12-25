// Firebase Remote Config without Firebase: fetch the template over Firebase's REST
// API (same project/API key the Android SDK uses) and serve it to the game by
// replacing its FirebaseRemoteConfigProvider + FirebaseRemoteConfig.GetValue.
// Remote config drives scheduled events (e.g. Pecking Order), ads logic, etc.
#include "common.h"

#ifndef CROSSY_WEB
#include <curl/curl.h>
#endif
#include <fstream>
#include <map>
#include <mutex>
#include <condition_variable>
#include <random>
#include <sstream>
#include <thread>
#include <sys/stat.h>

namespace {

// Read from game/firebase.conf (extracted from the APK's resources by tools/prepare_game.sh)
std::string kApiKey, kAppId, kProjectId, kProjectNumber;

bool load_firebase_conf() {
    std::ifstream f(paths::root + "/firebase.conf");
    std::string line;
    while (std::getline(f, line)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (k == "google_api_key") kApiKey = v;
        else if (k == "google_app_id") kAppId = v;
        else if (k == "project_id") kProjectId = v;
        else if (k == "gcm_defaultSenderId") kProjectNumber = v;
    }
    return !kApiKey.empty() && !kAppId.empty() && !kProjectId.empty() && !kProjectNumber.empty();
}

std::mutex g_mutex;
std::condition_variable g_cv;
bool g_ready = false;
std::map<std::string, std::string> g_entries;

#ifdef CROSSY_WEB
}
bool web_http_post(const std::string& url, const std::string& body, const std::vector<std::string>& headers, std::string& out);
namespace {
bool http_post(const std::string& url, const std::string& body, const std::vector<std::string>& headers, std::string& out) { return web_http_post(url, body, headers, out); }
#else
size_t curl_write(char* p, size_t s, size_t n, void* ud) {
    ((std::string*)ud)->append(p, s * n);
    return s * n;
}

bool http_post(const std::string& url, const std::string& body, const std::vector<std::string>& headers, std::string& out) {
    CURL* c = curl_easy_init();
    if (!c) return false;
    curl_slist* h = nullptr;
    h = curl_slist_append(h, "Content-Type: application/json");
    for (auto& x : headers) h = curl_slist_append(h, x.c_str());
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
    curl_easy_setopt(c, CURLOPT_POSTFIELDS, body.c_str());
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, curl_write);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &out);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 15L);
    CURLcode r = curl_easy_perform(c);
    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(h);
    curl_easy_cleanup(c);
    if (r != CURLE_OK || code != 200) {
        LOGW("remote config: POST %s -> curl %d http %ld", url.c_str(), r, code);
        return false;
    }
    return true;
}

#endif

// Tiny JSON reader: enough for {"entries": {"k": "v", ...}} and the installations response.
struct Json {
    const std::string& s;
    size_t i = 0;
    char at() const { return i < s.size() ? s[i] : 0; } // a cut-off answer leaves i past the end
    void ws() { while (i < s.size() && isspace((unsigned char)s[i])) i++; }
    bool hex4(unsigned& v) {
        v = 0;
        for (int n = 0; n < 4; n++, i++) {
            char c = at();
            if (!isxdigit((unsigned char)c)) return false;
            v = v << 4 | (c <= '9' ? c - '0' : (c | 32) - 'a' + 10);
        }
        return true;
    }
    bool str(std::string& out) {
        ws();
        if (i >= s.size() || s[i] != '"') return false;
        i++;
        out.clear();
        while (i < s.size() && s[i] != '"') {
            char c = s[i++];
            if (c != '\\') { out += c; continue; }
            if (i >= s.size()) return false;
            char e = s[i++];
            switch (e) {
            case 'n': out += '\n'; break; case 't': out += '\t'; break; case 'r': out += '\r'; break;
            case 'b': out += '\b'; break; case 'f': out += '\f'; break;
            case 'u': {
                unsigned cp, lo;
                if (!hex4(cp)) return false;
                if (cp >= 0xD800 && cp < 0xDC00 && s.compare(i, 2, "\\u") == 0) {
                    i += 2;
                    if (!hex4(lo) || lo < 0xDC00 || lo > 0xDFFF) return false;
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                }
                if (cp < 0x80) out += (char)cp;
                else if (cp < 0x800) { out += (char)(0xC0 | cp >> 6); out += (char)(0x80 | (cp & 63)); }
                else if (cp < 0x10000) { out += (char)(0xE0 | cp >> 12); out += (char)(0x80 | ((cp >> 6) & 63)); out += (char)(0x80 | (cp & 63)); }
                else { out += (char)(0xF0 | cp >> 18); out += (char)(0x80 | ((cp >> 12) & 63)); out += (char)(0x80 | ((cp >> 6) & 63)); out += (char)(0x80 | (cp & 63)); }
                break;
            }
            default: out += e;
            }
        }
        if (i >= s.size()) return false;
        i++;
        return true;
    }
    void skip() { // skip any value
        ws();
        if (i >= s.size()) return;
        char c = s[i];
        if (c == '"') { std::string t; str(t); return; }
        if (c == '{' || c == '[') {
            char close = c == '{' ? '}' : ']';
            i++;
            ws();
            if (at() == close) { i++; return; }
            for (;;) {
                if (c == '{') { std::string k; str(k); ws(); i++; /* : */ }
                skip();
                ws();
                if (at() == ',') { i++; continue; }
                i++;
                return;
            }
        }
        while (i < s.size() && !strchr(",}]", s[i])) i++;
    }
    // find value for key in the top-level object; positions i at the value
    bool find(const std::string& key) {
        ws();
        if (at() != '{') return false;
        i++;
        for (;;) {
            std::string k;
            if (!str(k)) return false;
            ws(); i++; // :
            if (k == key) { ws(); return true; }
            skip();
            ws();
            if (at() != ',') return false;
            i++;
        }
    }
};

bool parse_entries(const std::string& body, std::map<std::string, std::string>& out) {
    Json j{body};
    if (!j.find("entries")) return false;
    j.ws();
    if (j.at() != '{') return false;
    j.i++;
    for (;;) {
        j.ws();
        if (j.at() == '}') break;
        std::string k, v;
        if (!j.str(k)) return false;
        j.ws(); j.i++;
        if (!j.str(v)) return false;
        out[k] = v;
        j.ws();
        if (j.at() == ',') { j.i++; continue; }
        if (j.at() != '}') return false;
        break;
    }
    return !out.empty();
}

std::string load_file(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

std::string installation_id() {
    std::string path = paths::support + "/firebase_fid";
    std::string fid = load_file(path);
    if (fid.size() == 22) return fid;
    static const char* b64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::random_device rd;
    fid = "c"; // FIDs start with 0b0111xxxx -> c..f
    for (int i = 0; i < 21; i++) fid += b64[rd() % 64];
    std::ofstream(path) << fid;
    return fid;
}

void fetch_thread() {
    std::string cache = paths::support + "/remote_config.json";
    {
        std::map<std::string, std::string> e;
        if (parse_entries(load_file(cache), e)) {
            std::lock_guard<std::mutex> g(g_mutex);
            g_entries = std::move(e);
            g_ready = true;
            g_cv.notify_all();
            LOGI("remote config: %zu cached entries", g_entries.size());
        }
    }
    if (!load_firebase_conf()) {
        LOGW("remote config: no firebase.conf, using cache only");
        std::lock_guard<std::mutex> g(g_mutex);
        g_ready = true;
        g_cv.notify_all();
        return;
    }
    std::string fid = installation_id();
    std::string inst;
    std::string body = std::string("{\"fid\":\"") + fid + "\",\"appId\":\"" + kAppId + "\",\"authVersion\":\"FIS_v2\",\"sdkVersion\":\"a:18.0.0\"}";
    std::string token;
    if (http_post(std::string("https://firebaseinstallations.googleapis.com/v1/projects/") + kProjectId + "/installations", body,
                  {std::string("x-goog-api-key: ") + kApiKey}, inst)) {
        auto p = inst.find("\"token\"");
        if (p != std::string::npos) {
            Json j{inst};
            j.i = inst.find(':', p) + 1;
            if (!j.str(token)) token.clear();
        }
    }
    std::string fetched;
    std::string req = "{\"appInstanceId\":\"" + fid + "\",\"appInstanceIdToken\":\"" + token + "\",\"appId\":\"" + kAppId +
                      "\",\"countryCode\":\"US\",\"languageCode\":\"en-US\",\"platformVersion\":\"35\",\"timeZone\":\"America/Los_Angeles\","
                      "\"appVersion\":\"7.16.0\",\"appBuild\":\"267560\",\"packageName\":\"com.yodo1.crossyroad\",\"sdkVersion\":\"22.1.0\",\"analyticsUserProperties\":{}}";
    std::map<std::string, std::string> e;
    if (http_post(std::string("https://firebaseremoteconfig.googleapis.com/v1/projects/") + kProjectNumber + "/namespaces/firebase:fetch?key=" + kApiKey,
                  req, {"X-Goog-Firebase-Installations-Auth: " + token}, fetched) &&
        parse_entries(fetched, e)) {
        std::ofstream(cache + ".tmp", std::ios::binary) << fetched;
        rename((cache + ".tmp").c_str(), cache.c_str());
        std::lock_guard<std::mutex> g(g_mutex);
        g_entries = std::move(e);
        LOGI("remote config: fetched %zu entries", g_entries.size());
    }
    std::lock_guard<std::mutex> g(g_mutex);
    g_ready = true;
    g_cv.notify_all();
}

} // namespace

void remote_config_start() {
#ifndef CROSSY_WEB
    curl_global_init(CURL_GLOBAL_DEFAULT);
#endif
    std::thread(fetch_thread).detach();
}

// Blocks briefly (boot waits for remote config anyway) and returns a snapshot.
std::map<std::string, std::string> remote_config_entries(int waitMs) {
    std::unique_lock<std::mutex> g(g_mutex);
    g_cv.wait_for(g, std::chrono::milliseconds(waitMs), [] { return g_ready; });
    return g_entries;
}

bool remote_config_get(const std::string& key, std::string& out) {
    std::lock_guard<std::mutex> g(g_mutex);
    auto it = g_entries.find(key);
    if (it == g_entries.end()) return false;
    out = it->second;
    return true;
}
