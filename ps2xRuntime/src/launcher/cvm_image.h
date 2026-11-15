// CRI ROFS (.CVM) reader for the UN5 installer: a CVM is a small header plus an ISO9660 image whose table of
// contents (sectors 16 .. end of the directories) is encrypted with a key derived from a password. The game keeps
// that password in its own executable, so the installer finds it by testing the strings of the user's SLES_556.05.
// Format knowledge from roxfan's "ROFS tool" (CRI ROFS decryptor, 2010); this is an independent implementation.
#pragma once

#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "iso_install.h"

namespace un5install
{
namespace rofs
{
inline const std::vector<uint32_t> &primes()
{
    static const std::vector<uint32_t> p = [] {
        std::vector<uint32_t> v;
        for (uint32_t n = 16411; v.size() < 1024; ++n)
        {
            bool prime = true;
            for (uint32_t d = 2; d * d <= n; ++d)
                if (n % d == 0) { prime = false; break; }
            if (prime)
                v.push_back(n);
        }
        return v;
    }();
    return p;
}

inline uint32_t hashOne(const uint8_t *buf, int len, uint32_t start)
{
    const auto &pr = primes();
    uint32_t v = start & 0xFFFF;
    for (int i = 0; i < len; ++i)
    {
        const int b = static_cast<int8_t>(buf[i]);
        const uint32_t p = pr[128 + b] * v;
        v = pr[p & 0x3FF] & 0xFFFF;
    }
    return v;
}

inline void putDword(uint32_t v, uint8_t *b)
{
    b[0] = v >> 24; b[1] = v >> 16; b[2] = v >> 8; b[3] = v;
}
inline void putWord(uint32_t v, uint8_t *b) { b[0] = v >> 8; b[1] = v; }

inline void keyFromPassword(const uint8_t *pw, size_t len, uint8_t key[8])
{
    int32_t sum = 0;
    for (size_t k = 0; k < len; ++k)
    {
        const int32_t c = static_cast<int8_t>(pw[k]);
        sum = static_cast<int32_t>(static_cast<uint32_t>(c) * static_cast<uint32_t>(c + sum));
        for (size_t i = k + 1; i < len; ++i)
            sum += static_cast<int8_t>(pw[i]);
    }
    uint8_t tmp[4];
    putDword(0x100001u * static_cast<uint32_t>(sum), tmp);
    for (int j = 0; j < 4; ++j)
    {
        key[j * 2] = tmp[j];
        key[j * 2 + 1] = tmp[3 - j];
    }
    uint8_t *p = key;
    for (int c = 0; c < 4; ++c, p += 2)
        putWord(hashOne(p, 2, 18973), p);
}

inline void scramble(const uint8_t *src, const uint8_t *hash, uint8_t *dst, const char *sc)
{
    int p = 0;
    char type = '^';
    for (int i = 0; i < 8; ++i)
    {
        while (sc[p] == ' ')
            ++p;
        if (sc[p] == '^' || sc[p] == '+')
            type = sc[p++];
        const char o1 = sc[p++], o2 = sc[p++];
        uint8_t b = src[o2 - '0'];
        if (o1 != '.')
            b = type == '^' ? static_cast<uint8_t>(b ^ hash[o1 - '0']) : static_cast<uint8_t>(b + hash[o1 - '0']);
        dst[i] = b;
    }
}

// Decrypts one 2048-byte sector in place; `sec` is the logical sector number.
inline void decryptSector(uint8_t *data, uint32_t sec, const uint8_t key[8])
{
    static const char *const kScr[9] = {"^03 .0 37 .4 .1 26 .2 15", "^12 .7 .5 23 00 .6 .4 31", "^.1 27 .6 12 35 .3 00 .4",
                                        "+23 .6 .0 .2 04 11 .7 35", "+.7 30 02 16 .4 .3 .5 21", "+.2 23 .6 07 .0 11 .4 35",
                                        "+03 .7^12 .6 .1 25 .0+34", " .7^34 .3+21 .0 .2 15^06", " .3^10 .6+04^32 .7 .1+25"};
    uint32_t seed = key[5];
    for (int off = 0; off < 2048; off += 8)
    {
        uint8_t d[4];
        putDword(sec * seed * 0x100001u, d);
        const uint32_t v1 = hashOne(d, 4, 18973), v2 = hashOne(d, 4, 21503), v3 = hashOne(d, 4, 24001);
        const uint32_t idx = v1 % 9;
        uint8_t hash[4], lk[8];
        putWord(v2, hash);
        putWord(v3, hash + 2);
        scramble(key, hash, lk, kScr[idx]);
        seed = idx + off;
        for (int i = 0; i < 8; ++i)
        {
            data[off + i] ^= lk[i];
            seed *= lk[i];
        }
    }
}
} // namespace rofs

inline uint32_t be32(const uint8_t *p) { return (static_cast<uint32_t>(p[0]) << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }

// A .CVM stored as a file of an outer ISO (or any contiguous byte range), exposed as an ISO9660 image.
class CvmSource
{
public:
    // `readAt(offset, n, dst)` reads bytes of the CVM file.
    using ReadAt = std::function<bool(uint64_t, uint32_t, uint8_t *)>;

    bool open(ReadAt readAt, const std::vector<uint8_t> &gameExe, std::string &err)
    {
        m_read = std::move(readAt);
        uint8_t h[0x800 + 0x40];
        if (!m_read(0, sizeof(h), h) || std::memcmp(h, "CVMH", 4) != 0 || std::memcmp(h + 0x800, "ZONE", 4) != 0)
        {
            err = "not a CVM file";
            return false;
        }
        const uint32_t flags = be32(h + 0x30);
        m_isoStart = be32(h + 0x88);
        m_zoneSector = be32(h + 0x800 + 12 + 32);
        m_encrypted = (flags & 0x10) != 0;
        if (m_encrypted)
        {
            // the right password turns the PVD (sector 16) into "CD001"
            std::vector<uint8_t> enc(2048);
            if (!m_read(static_cast<uint64_t>(m_isoStart + 16) * 2048, 2048, enc.data()))
            {
                err = "cannot read the CVM table of contents";
                return false;
            }
            if (!findKey(gameExe, enc))
            {
                err = "could not find the CVM password in the game executable";
                return false;
            }
        }
        return true;
    }

    bool read(uint32_t lba, uint8_t *out)
    {
        if (!m_read(static_cast<uint64_t>(lba + m_isoStart) * 2048, 2048, out))
            return false;
        if (m_encrypted && lba >= 16 && lba < m_endDir)
            rofs::decryptSector(out, lba + m_zoneSector - m_isoStart, m_key);
        return true;
    }

    // After the directory tree was listed: sectors from 16 up to here are encrypted, the rest is plain data.
    void setEndOfToc(uint32_t endLba) { m_endDir = endLba; }

private:
    bool findKey(const std::vector<uint8_t> &exe, const std::vector<uint8_t> &enc)
    {
        // every printable-ASCII run of 3..40 characters is a candidate password
        size_t i = 0;
        std::vector<uint8_t> tmp(2048);
        while (i < exe.size())
        {
            if (exe[i] < 0x21 || exe[i] > 0x7E)
            {
                ++i;
                continue;
            }
            size_t j = i;
            while (j < exe.size() && exe[j] >= 0x21 && exe[j] <= 0x7E && j - i < 40)
                ++j;
            const size_t len = j - i;
            if (len >= 3)
            {
                uint8_t key[8];
                rofs::keyFromPassword(&exe[i], len, key);
                tmp = enc;
                rofs::decryptSector(tmp.data(), 16, key);
                if (std::memcmp(&tmp[1], "CD001", 5) == 0)
                {
                    std::memcpy(m_key, key, 8);
                    return true;
                }
            }
            i = j;
        }
        return false;
    }

    ReadAt m_read;
    uint32_t m_isoStart = 0, m_zoneSector = 0;
    uint32_t m_endDir = 0xFFFFFFFFu;
    bool m_encrypted = false;
    uint8_t m_key[8]{};
};
} // namespace un5install
