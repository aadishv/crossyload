#include "zip.h"
#include <zlib.h>
#include <cstdio>
#include <cstring>
#include <set>

static uint16_t u16(const uint8_t* p) { return p[0] | (p[1] << 8); }
static uint32_t u32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint64_t u64(const uint8_t* p) { return u32(p) | ((uint64_t)u32(p + 4) << 32); }

bool ZipFile::open(const std::string& p) {
    path = p;
    FILE* f = fopen(p.c_str(), "rb");
    if (!f) return false;
    fseeko(f, 0, SEEK_END);
    off_t size = ftello(f);
    size_t tail = size < 70000 ? (size_t)size : 70000;
    std::vector<uint8_t> buf(tail);
    fseeko(f, size - tail, SEEK_SET);
    fread(buf.data(), 1, tail, f);
    long eocd = -1;
    for (long i = (long)tail - 22; i >= 0; i--)
        if (u32(&buf[i]) == 0x06054b50) { eocd = i; break; }
    if (eocd < 0) { fclose(f); return false; }
    uint64_t cdCount = u16(&buf[eocd + 10]);
    uint64_t cdSize = u32(&buf[eocd + 12]);
    uint64_t cdOff = u32(&buf[eocd + 16]);
    // zip64 locator
    if (eocd >= 20 && u32(&buf[eocd - 20]) == 0x07064b50) {
        uint64_t z64 = u64(&buf[eocd - 20 + 8]);
        uint8_t rec[56];
        fseeko(f, z64, SEEK_SET);
        fread(rec, 1, 56, f);
        if (u32(rec) == 0x06064b50) {
            cdCount = u64(rec + 32);
            cdSize = u64(rec + 40);
            cdOff = u64(rec + 48);
        }
    }
    std::vector<uint8_t> cd(cdSize);
    fseeko(f, cdOff, SEEK_SET);
    fread(cd.data(), 1, cdSize, f);
    fclose(f);
    size_t pos = 0;
    for (uint64_t i = 0; i < cdCount && pos + 46 <= cd.size(); i++) {
        const uint8_t* e = &cd[pos];
        if (u32(e) != 0x02014b50) break;
        Entry en;
        en.method = u16(e + 10);
        en.compSize = u32(e + 20);
        en.size = u32(e + 24);
        uint16_t nameLen = u16(e + 28), extraLen = u16(e + 30), commentLen = u16(e + 32);
        en.localOffset = u32(e + 42);
        std::string name((const char*)e + 46, nameLen);
        const uint8_t* extra = e + 46 + nameLen;
        for (size_t x = 0; x + 4 <= extraLen;) {
            uint16_t id = u16(extra + x), len = u16(extra + x + 2);
            if (id == 1) {
                const uint8_t* z = extra + x + 4;
                if (en.size == 0xFFFFFFFF) { en.size = u64(z); z += 8; }
                if (en.compSize == 0xFFFFFFFF) { en.compSize = u64(z); z += 8; }
                if (en.localOffset == 0xFFFFFFFF) { en.localOffset = u64(z); }
            }
            x += 4 + len;
        }
        entries[name] = en;
        pos += 46 + nameLen + extraLen + commentLen;
    }
    return true;
}

bool ZipFile::read(const std::string& name, std::vector<uint8_t>& out) const {
    auto it = entries.find(name);
    if (it == entries.end()) return false;
    const Entry& en = it->second;
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    uint8_t lh[30];
    fseeko(f, en.localOffset, SEEK_SET);
    fread(lh, 1, 30, f);
    uint64_t dataOff = en.localOffset + 30 + u16(lh + 26) + u16(lh + 28);
    std::vector<uint8_t> comp(en.compSize);
    fseeko(f, dataOff, SEEK_SET);
    fread(comp.data(), 1, en.compSize, f);
    fclose(f);
    if (en.method == 0) { out = std::move(comp); return true; }
    if (en.method != 8) return false;
    out.resize(en.size);
    z_stream zs{};
    inflateInit2(&zs, -MAX_WBITS);
    zs.next_in = comp.data();
    zs.avail_in = (uInt)comp.size();
    zs.next_out = out.data();
    zs.avail_out = (uInt)out.size();
    int r = inflate(&zs, Z_FINISH);
    inflateEnd(&zs);
    return r == Z_STREAM_END;
}

bool ZipFile::isDir(const std::string& name) const {
    std::string prefix = name.empty() || name.back() == '/' ? name : name + "/";
    for (auto& e : entries)
        if (e.first.compare(0, prefix.size(), prefix) == 0) return true;
    return false;
}

std::vector<std::string> ZipFile::list(const std::string& dir) const {
    std::string prefix = dir.empty() || dir.back() == '/' ? dir : dir + "/";
    std::set<std::string> names;
    for (auto& e : entries) {
        if (e.first.compare(0, prefix.size(), prefix) != 0) continue;
        std::string rest = e.first.substr(prefix.size());
        auto slash = rest.find('/');
        if (slash != std::string::npos) rest = rest.substr(0, slash);
        if (!rest.empty()) names.insert(rest);
    }
    return {names.begin(), names.end()};
}
