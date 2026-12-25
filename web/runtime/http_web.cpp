#include "crw.h"
#include <string>
// Synchronous POST through the host (a sync XHR inside this thread's worker).
bool http_post(const std::string& url, const std::string& body, const std::string& header, std::string& out) {
    if (crw_native) return false;
    std::string r = url + "\n"; r += header + "\n\n" + body;
    out.resize(4 << 20);
    long n = h_fetch(r.data(), out.size(), &out[0], r.size());
    out.resize(n > 0 ? n : 0);
    return n > 0;
}
