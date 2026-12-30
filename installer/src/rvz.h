#pragma once
#include <cstdint>
#include <functional>
#include <vector>
namespace mgs {
// GameCube RVZ/WIA image (Dolphin docs/WiaAndRvz.md), uncompressed or zstd. raw(off, dst, n) reads the file.
class Rvz {
public:
    using Raw = std::function<void(uint64_t, void*, size_t)>;
    explicit Rvz(Raw r);                  // throws const char* with the reason
    void read(uint64_t off, void* d, size_t n);
private:
    struct Area { uint64_t off, size; uint32_t group, count; };
    struct Group { uint64_t off; uint32_t size, packed; bool zip; };
    std::vector<uint8_t> inflate(const std::vector<uint8_t>& s, size_t max);
    void load(size_t area, uint32_t g);
    Raw raw; uint32_t method = 0, chunk = 0; uint8_t head[0x80]; std::vector<Area> areas; std::vector<Group> groups;
    size_t c_area = ~size_t(0); uint32_t c_group = ~0u; std::vector<uint8_t> cache;
};
}
