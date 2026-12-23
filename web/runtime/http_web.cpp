#include "crw.h"
#include <string>
#include <vector>
// Synchronous POST through the host (a sync XHR inside this thread's worker).
bool web_http_post(const std::string& url, const std::string& body, const std::vector<std::string>& headers, std::string& out) {
    if (crw_native) return false;
    std::string r = url + "\n"; for (auto& h : headers) r += h + "\n"; r += "\n" + body;
    out.resize(4 << 20);
    long n = h_fetch(r.data(), out.size(), &out[0], r.size());
    out.resize(n > 0 ? n : 0);
    return n > 0;
}
