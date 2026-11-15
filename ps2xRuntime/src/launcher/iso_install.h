// ISO9660 reader + game-file installer for the UN5 launcher. Header-only, standard C++ only (no UI).
// The disc is validated by the PCSX2-style ELF CRC (XOR of the 32-bit words of SLES_556.05) = C071D4C1.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

#include "iso_manifest.h"

namespace un5install
{
constexpr uint32_t kElfCrc = 0xC071D4C1u;
constexpr const char *kElfName = "SLES_556.05";

struct IsoEntry
{
    std::string path; // relative, '/' separated, no version suffix
    uint32_t lba = 0;
    uint32_t size = 0;
    bool dir = false;
};

class IsoImage
{
public:
    bool open(const std::filesystem::path &p, std::string &err)
    {
        m_f.open(p, std::ios::binary);
        if (!m_f)
        {
            err = "cannot open file";
            return false;
        }
        // 2048 (plain .iso), 2352 raw mode1 (data at +16) or mode2/form1 (data at +24)
        struct Layout { uint32_t stride, off; };
        const Layout layouts[] = {{2048, 0}, {2352, 16}, {2352, 24}};
        for (const Layout &l : layouts)
        {
            m_stride = l.stride;
            m_off = l.off;
            uint8_t s[2048];
            if (readSector(16, s) && std::memcmp(s + 1, "CD001", 5) == 0)
            {
                m_pvd.assign(s, s + 2048);
                return true;
            }
        }
        err = "not an ISO9660 image";
        return false;
    }

    // Uses a custom 2048-byte sector source (e.g. a CVM) instead of a file.
    bool openSource(std::function<bool(uint32_t, uint8_t *)> src, std::string &err)
    {
        m_src = std::move(src);
        uint8_t s[2048];
        if (!readSector(16, s) || std::memcmp(s + 1, "CD001", 5) != 0)
        {
            err = "not an ISO9660 image";
            return false;
        }
        m_pvd.assign(s, s + 2048);
        return true;
    }

    // End (exclusive) of the last directory sector seen by listFiles().
    uint32_t dirEnd() const { return m_dirEnd; }

    bool readSector(uint32_t lba, uint8_t *out2048)
    {
        if (m_src)
            return m_src(lba, out2048);
        m_f.clear();
        m_f.seekg(static_cast<std::streamoff>(lba) * m_stride + m_off, std::ios::beg);
        m_f.read(reinterpret_cast<char *>(out2048), 2048);
        return m_f.gcount() == 2048;
    }

    // Reads `size` bytes starting at `lba` (contiguous file data).
    bool readBytes(uint32_t lba, uint32_t size, std::vector<uint8_t> &out)
    {
        out.resize(size);
        return readInto(lba, 0, size, out.data());
    }

    // Reads `n` bytes at byte offset `pos` of the file that starts at `lba`.
    bool readInto(uint32_t lba, uint64_t pos, uint32_t n, uint8_t *dst)
    {
        uint8_t sec[2048];
        uint32_t done = 0;
        while (done < n)
        {
            const uint64_t at = pos + done;
            if (!readSector(lba + static_cast<uint32_t>(at / 2048), sec))
                return false;
            const uint32_t o = static_cast<uint32_t>(at % 2048);
            const uint32_t c = (std::min<uint32_t>)(2048 - o, n - done);
            std::memcpy(dst + done, sec + o, c);
            done += c;
        }
        return true;
    }

    // Lists every file (recursively) under the root directory.
    bool listFiles(std::vector<IsoEntry> &files, std::string &err)
    {
        const uint8_t *root = m_pvd.data() + 156;
        walk(rd32(root + 2), rd32(root + 10), "", files, 0, err);
        return err.empty();
    }

private:
    static uint32_t rd32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24); }

    void walk(uint32_t lba, uint32_t size, const std::string &prefix, std::vector<IsoEntry> &out, int depth, std::string &err)
    {
        if (depth > 16 || size > 64u * 1024 * 1024)
        {
            err = "directory tree too deep or too large";
            return;
        }
        std::vector<uint8_t> dir;
        if (!readBytes(lba, size, dir))
        {
            err = "read error in directory";
            return;
        }
        m_dirEnd = (std::max)(m_dirEnd, lba + (size + 2047) / 2048);
        size_t i = 0;
        while (i < dir.size())
        {
            const uint8_t len = dir[i];
            if (len == 0)
            {
                i = (i / 2048 + 1) * 2048; // records do not cross sector boundaries
                continue;
            }
            if (i + len > dir.size() || len < 34)
                break;
            const uint8_t *r = &dir[i];
            const uint8_t nl = r[32];
            if (!(nl == 1 && (r[33] == 0 || r[33] == 1)) && 33u + nl <= len)
            {
                std::string name(reinterpret_cast<const char *>(r + 33), nl);
                const size_t semi = name.find(';');
                if (semi != std::string::npos)
                    name.resize(semi);
                while (!name.empty() && name.back() == '.')
                    name.pop_back();
                if (!name.empty() && name.find_first_of("/\\:") == std::string::npos && name != "..")
                {
                    IsoEntry e;
                    e.path = prefix + name;
                    e.lba = rd32(r + 2);
                    e.size = rd32(r + 10);
                    e.dir = (r[25] & 2) != 0;
                    if (e.dir)
                        walk(e.lba, e.size, e.path + "/", out, depth + 1, err);
                    else
                        out.push_back(e);
                    if (!err.empty())
                        return;
                }
            }
            i += len;
        }
    }

    std::function<bool(uint32_t, uint8_t *)> m_src;
    uint32_t m_dirEnd = 0;
    std::ifstream m_f;
    uint32_t m_stride = 2048, m_off = 0;
    std::vector<uint8_t> m_pvd;
};

inline uint32_t elfCrc(const std::vector<uint8_t> &d)
{
    uint32_t x = 0;
    for (size_t i = 0; i + 4 <= d.size(); i += 4)
        x ^= d[i] | (d[i + 1] << 8) | (d[i + 2] << 16) | (static_cast<uint32_t>(d[i + 3]) << 24);
    return x;
}

inline bool iequals(const std::string &a, const std::string &b)
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
            return false;
    return true;
}

struct VerifyResult
{
    bool ok = false;
    uint32_t crc = 0;
    std::string error;
};

// Opens the ISO, finds SLES_556.05 in the root and checks its CRC.
inline VerifyResult verifyIso(IsoImage &iso, const std::filesystem::path &p, std::vector<IsoEntry> &files)
{
    VerifyResult r;
    if (!iso.open(p, r.error))
        return r;
    if (!iso.listFiles(files, r.error))
        return r;
    for (const IsoEntry &e : files)
    {
        if (iequals(e.path, kElfName))
        {
            std::vector<uint8_t> elf;
            if (e.size < 0x1000 || e.size > 64u * 1024 * 1024 || !iso.readBytes(e.lba, e.size, elf))
            {
                r.error = "cannot read the game executable";
                return r;
            }
            r.crc = elfCrc(elf);
            r.ok = r.crc == kElfCrc;
            if (!r.ok)
                r.error = "wrong disc (executable CRC differs)";
            return r;
        }
    }
    r.error = std::string(kElfName) + " not found in the image";
    return r;
}

inline uint32_t crc32Update(uint32_t crc, const uint8_t *d, size_t n)
{
    static const auto table = [] {
        std::vector<uint32_t> t(256);
        for (uint32_t i = 0; i < 256; ++i)
        {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k)
                c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    crc = ~crc;
    for (size_t i = 0; i < n; ++i)
        crc = table[(crc ^ d[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

// Checks the whole disc: the file set must equal the manifest and every file's size and CRC32 must match.
// progress(done, total) in bytes; returns false to cancel. On failure `err` names the file.
inline bool verifyAll(IsoImage &iso, const std::vector<IsoEntry> &files, const std::function<bool(uint64_t, uint64_t)> &progress,
                      std::string &err)
{
    constexpr size_t n = sizeof(kManifest) / sizeof(kManifest[0]);
    if (files.size() != n)
    {
        err = "the disc has " + std::to_string(files.size()) + " files, expected " + std::to_string(n);
        return false;
    }
    uint64_t total = 0;
    for (const IsoEntry &e : files)
        total += e.size;
    uint64_t done = 0;
    std::vector<uint8_t> buf(1u << 20);
    for (const ManifestFile &m : kManifest)
    {
        const IsoEntry *found = nullptr;
        for (const IsoEntry &e : files)
            if (iequals(e.path, m.path))
                found = &e;
        if (!found)
        {
            err = std::string("missing file: ") + m.path;
            return false;
        }
        if (found->size != m.size)
        {
            err = std::string("wrong size: ") + m.path;
            return false;
        }
        uint32_t crc = 0;
        for (uint64_t pos = 0; pos < m.size;)
        {
            const uint32_t c = static_cast<uint32_t>(std::min<uint64_t>(buf.size(), m.size - pos));
            if (!iso.readInto(found->lba, pos, c, buf.data()))
            {
                err = std::string("read error in ") + m.path;
                return false;
            }
            crc = crc32Update(crc, buf.data(), c);
            pos += c;
            done += c;
            if (!progress(done, total))
            {
                err = "cancelled";
                return false;
            }
        }
        if (crc != m.crc)
        {
            err = std::string("corrupted or modified file: ") + m.path;
            return false;
        }
    }
    return true;
}

// Extracts every file under `dest`. progress(done, total) in bytes; returns false to cancel.
inline bool extractAll(IsoImage &iso, const std::vector<IsoEntry> &files, const std::filesystem::path &dest,
                       const std::function<bool(uint64_t, uint64_t)> &progress, std::string &err)
{
    namespace fs = std::filesystem;
    uint64_t total = 0;
    for (const IsoEntry &e : files)
        total += e.size;
    uint64_t done = 0;
    std::vector<uint8_t> buf(1u << 20);
    std::error_code ec;
    for (const IsoEntry &e : files)
    {
        const fs::path out = dest / fs::path(e.path);
        fs::create_directories(out.parent_path(), ec);
        if (ec)
        {
            err = "cannot create " + out.parent_path().string();
            return false;
        }
        std::ofstream o(out, std::ios::binary | std::ios::trunc);
        if (!o)
        {
            err = "cannot write " + out.string();
            return false;
        }
        for (uint64_t pos = 0; pos < e.size;)
        {
            const uint32_t n = static_cast<uint32_t>(std::min<uint64_t>(buf.size(), e.size - pos));
            if (!iso.readInto(e.lba, pos, n, buf.data()))
            {
                err = "read error in " + e.path;
                return false;
            }
            o.write(reinterpret_cast<const char *>(buf.data()), n);
            if (!o)
            {
                err = "disk full or write error in " + out.string();
                return false;
            }
            pos += n;
            done += n;
            if (!progress(done, total))
            {
                err = "cancelled";
                return false;
            }
        }
    }
    return true;
}
} // namespace un5install
