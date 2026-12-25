#pragma once
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

// Minimal read-only zip reader (stored + deflate) for APK assets.
class ZipFile {
public:
    struct Entry { uint64_t localOffset; uint64_t compSize, size; uint16_t method; };
    bool open(const std::string& path);
    bool read(const std::string& name, std::vector<uint8_t>& out) const;
    std::vector<std::string> list(const std::string& dir) const;
    std::unordered_map<std::string, Entry> entries;
private:
    std::string path;
};
