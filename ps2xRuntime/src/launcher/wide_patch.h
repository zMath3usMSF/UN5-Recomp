// The widescreen copies of the game's files (DATA\ROFS_WIDE, read by the game when 16:9 is on). The launcher carries a
// table of differences (res/un5_wide.bin, made by tools/ccs/make_wide_patch.py) and applies it to the player's own files.
#pragma once

#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

#include "gunzip.h"
#include "iso_install.h"

namespace un5install
{
constexpr const char *kWideDir = "DATA/ROFS_WIDE";
constexpr const char *kWideMark = ".table"; // holds the CRC32 of the table that made the copies

inline uint32_t widePatchId(const std::vector<uint8_t> &table) { return crc32Update(0, table.data(), table.size()); }

// The copies are there and are the ones of this table. Copies made by hand with the tools have no mark: they are kept.
inline bool wideIsCurrent(const std::filesystem::path &game, uint32_t id)
{
    std::error_code ec;
    const std::filesystem::path dir = game / kWideDir;
    if (!std::filesystem::is_directory(dir, ec))
        return false;
    std::ifstream f(dir / kWideMark);
    uint32_t have = 0;
    return !f || (f >> have && have == id);
}

inline bool applyWidePatch(const std::vector<uint8_t> &table, const std::filesystem::path &game,
                           const std::function<bool(uint64_t, uint64_t)> &progress, std::string &err)
{
    namespace fs = std::filesystem;
    std::vector<uint8_t> raw;
    if (!gunzip(table, raw, err))
        return false;
    size_t p = 8;
    bool bad = raw.size() < 12 || std::memcmp(raw.data(), "UN5WIDE1", 8) != 0;
    const auto u32 = [&]() -> uint32_t {
        uint32_t v = 0;
        if (bad || p + 4 > raw.size())
            bad = true;
        else
            std::memcpy(&v, raw.data() + p, 4), p += 4;
        return v;
    };
    const uint32_t count = u32();
    const fs::path rofs = game / "DATA/ROFS", wide = game / kWideDir;
    std::error_code ec;
    fs::create_directories(wide, ec);
    {
        std::ofstream mark(wide / kWideMark, std::ios::trunc); // 0 = not finished: made again next time
        mark << 0;
    }
    std::vector<uint8_t> data;
    for (uint32_t i = 0; i < count && !bad; ++i)
    {
        if (p + 2 > raw.size())
            break;
        const size_t len = raw[p] | (raw[p + 1] << 8);
        p += 2;
        if (p + len > raw.size())
            break;
        const std::string name(reinterpret_cast<const char *>(raw.data() + p), len);
        p += len;
        const uint32_t size = u32(), before = u32(), after = u32(), runs = u32();
        if (bad || name.find("..") != std::string::npos)
            break;
        std::ifstream in(rofs / name, std::ios::binary);
        data.assign(size, 0);
        // a file the player changed is left out: the game then reads the player's own
        const bool known = in && in.read(reinterpret_cast<char *>(data.data()), size) && in.peek() == EOF && crc32Update(0, data.data(), size) == before;
        size_t at = 0;
        for (uint32_t r = 0; r < runs && !bad; ++r)
        {
            at += static_cast<size_t>(u32()) * 4;
            for (uint32_t n = u32(); n && !bad; --n, at += 4)
            {
                const uint32_t d = u32();
                uint32_t v = 0;
                if (at + 4 > size)
                {
                    bad = true;
                    break;
                }
                std::memcpy(&v, data.data() + at, 4);
                v += d;
                std::memcpy(data.data() + at, &v, 4);
            }
        }
        if (!bad && !known)
            continue;
        if (bad || crc32Update(0, data.data(), size) != after)
        {
            bad = true;
            break;
        }
        const fs::path out = wide / name;
        fs::create_directories(out.parent_path(), ec);
        std::ofstream o(out, std::ios::binary | std::ios::trunc);
        if (!o || !o.write(reinterpret_cast<const char *>(data.data()), size))
        {
            err = "disk full or write error in " + out.string();
            return false;
        }
        if (!progress(i + 1, count))
        {
            err = "cancelled";
            return false;
        }
    }
    if (bad || p != raw.size())
    {
        err = "corrupt widescreen table";
        return false;
    }
    std::ofstream mark(wide / kWideMark, std::ios::trunc);
    mark << widePatchId(table);
    return static_cast<bool>(mark);
}
} // namespace un5install
