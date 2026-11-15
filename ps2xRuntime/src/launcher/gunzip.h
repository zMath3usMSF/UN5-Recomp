// Minimal gzip/DEFLATE decoder (RFC 1951/1952) for the installer: the game's .ccs files are stored gzipped on the
// disc, and the host-filesystem layout wants them plain.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "iso_install.h"

namespace un5install
{
namespace inflate
{
struct Huffman
{
    uint16_t count[16]{};
    std::vector<uint16_t> symbol;

    void build(const uint8_t *lengths, int n)
    {
        for (uint16_t &c : count)
            c = 0;
        for (int i = 0; i < n; ++i)
            ++count[lengths[i]];
        count[0] = 0;
        uint16_t offs[16];
        offs[1] = 0;
        for (int i = 1; i < 15; ++i)
            offs[i + 1] = static_cast<uint16_t>(offs[i] + count[i]);
        symbol.assign(static_cast<size_t>(n), 0);
        for (int i = 0; i < n; ++i)
            if (lengths[i])
                symbol[offs[lengths[i]]++] = static_cast<uint16_t>(i);
    }
};

struct Reader
{
    const uint8_t *p;
    size_t n, pos = 0;
    uint32_t bitBuf = 0;
    int bitCnt = 0;
    bool eof = false;

    int bits(int need)
    {
        uint32_t val = bitBuf;
        while (bitCnt < need)
        {
            if (pos >= n)
            {
                eof = true;
                return 0;
            }
            val |= static_cast<uint32_t>(p[pos++]) << bitCnt;
            bitCnt += 8;
        }
        bitBuf = val >> need;
        bitCnt -= need;
        return static_cast<int>(val & ((1u << need) - 1));
    }

    int decode(const Huffman &h)
    {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len <= 15; ++len)
        {
            code |= bits(1);
            const int cnt = h.count[len];
            if (code - cnt < first)
                return h.symbol[static_cast<size_t>(index + (code - first))];
            index += cnt;
            first += cnt;
            first <<= 1;
            code <<= 1;
            if (eof)
                return -1;
        }
        return -1;
    }
};

inline bool codes(Reader &r, std::vector<uint8_t> &out, const Huffman &lit, const Huffman &dist)
{
    static const uint16_t lbase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const uint16_t lext[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const uint16_t dbase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static const uint16_t dext[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    for (;;)
    {
        int sym = r.decode(lit);
        if (sym < 0)
            return false;
        if (sym < 256)
            out.push_back(static_cast<uint8_t>(sym));
        else if (sym == 256)
            return true;
        else
        {
            sym -= 257;
            if (sym >= 29)
                return false;
            const int len = lbase[sym] + r.bits(lext[sym]);
            const int ds = r.decode(dist);
            if (ds < 0 || ds >= 30)
                return false;
            const size_t d = dbase[ds] + static_cast<size_t>(r.bits(dext[ds]));
            if (d > out.size() || r.eof)
                return false;
            const size_t from = out.size() - d;
            for (int i = 0; i < len; ++i)
                out.push_back(out[from + i]);
        }
    }
}

inline bool run(const uint8_t *data, size_t n, std::vector<uint8_t> &out)
{
    Reader r{data, n};
    for (int last = 0; !last;)
    {
        last = r.bits(1);
        const int type = r.bits(2);
        if (r.eof)
            return false;
        if (type == 0)
        {
            r.bitBuf = 0;
            r.bitCnt = 0;
            if (r.pos + 4 > n)
                return false;
            const uint32_t len = data[r.pos] | (data[r.pos + 1] << 8);
            r.pos += 4;
            if (r.pos + len > n)
                return false;
            out.insert(out.end(), data + r.pos, data + r.pos + len);
            r.pos += len;
        }
        else if (type == 1)
        {
            uint8_t l[288];
            for (int i = 0; i < 144; ++i) l[i] = 8;
            for (int i = 144; i < 256; ++i) l[i] = 9;
            for (int i = 256; i < 280; ++i) l[i] = 7;
            for (int i = 280; i < 288; ++i) l[i] = 8;
            Huffman lit, dist;
            lit.build(l, 288);
            uint8_t dl[30];
            for (uint8_t &x : dl) x = 5;
            dist.build(dl, 30);
            if (!codes(r, out, lit, dist))
                return false;
        }
        else if (type == 2)
        {
            static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
            const int nlen = r.bits(5) + 257, ndist = r.bits(5) + 1, ncode = r.bits(4) + 4;
            if (nlen > 286 || ndist > 30)
                return false;
            uint8_t lengths[320] = {};
            for (int i = 0; i < ncode; ++i)
                lengths[order[i]] = static_cast<uint8_t>(r.bits(3));
            Huffman lencode;
            lencode.build(lengths, 19);
            int idx = 0;
            uint8_t all[320] = {};
            while (idx < nlen + ndist)
            {
                int sym = r.decode(lencode);
                if (sym < 0)
                    return false;
                if (sym < 16)
                    all[idx++] = static_cast<uint8_t>(sym);
                else
                {
                    int len = 0, rep;
                    if (sym == 16)
                    {
                        if (idx == 0)
                            return false;
                        len = all[idx - 1];
                        rep = 3 + r.bits(2);
                    }
                    else if (sym == 17)
                        rep = 3 + r.bits(3);
                    else
                        rep = 11 + r.bits(7);
                    if (idx + rep > nlen + ndist)
                        return false;
                    while (rep--)
                        all[idx++] = static_cast<uint8_t>(len);
                }
            }
            Huffman lit, dist;
            lit.build(all, nlen);
            dist.build(all + nlen, ndist);
            if (!codes(r, out, lit, dist))
                return false;
        }
        else
            return false;
    }
    return true;
}
} // namespace inflate

inline bool isGzip(const uint8_t *d, size_t n) { return n >= 18 && d[0] == 0x1F && d[1] == 0x8B && d[2] == 8; }

// Decompresses a whole gzip file (single member); checks the CRC32 and size of the trailer.
inline bool gunzip(const std::vector<uint8_t> &in, std::vector<uint8_t> &out, std::string &err)
{
    if (!isGzip(in.data(), in.size()))
    {
        err = "not a gzip file";
        return false;
    }
    size_t p = 10;
    const uint8_t flg = in[3];
    if (flg & 4)
        p += 2 + (in[p] | (in[p + 1] << 8));
    if (flg & 8)
        while (p < in.size() && in[p++]) {}
    if (flg & 16)
        while (p < in.size() && in[p++]) {}
    if (flg & 2)
        p += 2;
    if (p + 8 > in.size())
    {
        err = "truncated gzip";
        return false;
    }
    out.clear();
    if (!inflate::run(in.data() + p, in.size() - p - 8, out))
    {
        err = "corrupt deflate stream";
        return false;
    }
    const uint8_t *t = in.data() + in.size() - 8;
    const uint32_t crc = t[0] | (t[1] << 8) | (t[2] << 16) | (static_cast<uint32_t>(t[3]) << 24);
    const uint32_t isz = t[4] | (t[5] << 8) | (t[6] << 16) | (static_cast<uint32_t>(t[7]) << 24);
    if (static_cast<uint32_t>(out.size()) != isz || crc32Update(0, out.data(), out.size()) != crc)
    {
        err = "gzip CRC or size mismatch";
        return false;
    }
    return true;
}
} // namespace un5install
