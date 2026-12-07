// Texturas HD no formato do PCSX2 (gs_texreplace.h).
//
// O nome de cada arquivo e o do GSTextureReplacements do PCSX2: TEX0Hash = XXH3-64 (semente 0) dos dados da textura,
// CLUTHash = XXH3-64 da paleta ja expandida (m_buff32: 16 ou 256 u32 RGBA na ordem dos indices), e os bits
// PSM | TW << 6 | TH << 10 | TA0 << 15 | AEM << 23 | TA1 << 24 (TEXA so nos formatos de 24/16 bits diretos).
// Os dados entram como em HashTextureLevel: os blocos crus de 256 bytes da VRAM na ordem do retangulo alinhado a
// blocos (CT32/T8/T4 com pelo menos um bloco e sem regiao), ou os texels expandidos (indices de 1 byte nas
// paletizadas, RGBA8 com TEXA nas outras), incluindo o deslocamento sem << 2 que o PCSX2 aplica na regiao em X.
//
// O PCSX2 ainda pode estreitar a regiao pela ultima transferencia (CreateSource) e misturar a cadeia de mipmaps no
// hash (HWMipmap): aqui vao como candidatos - a regiao 0..LxA de cada tamanho que o pacote tem para aquele
// PSM/TW/TH, e a cadeia de mips quando o desenho usa mipmap. O indice casa so o par de hashes, como o loader do
// BT3: pacotes de PCSX2 antigos gravavam o TEXA em outra posicao dos bits (mesmos hashes, terceiro campo diferente).

#include "runtime/gs/gs_texreplace.h"
#include "runtime/gs/gs_types.h"
#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt4.h"
#include "runtime/gs/ps2_gs_psmt8.h"
#include "ps2_runtime.h"

#define XXH_INLINE_ALL
#include "thirdparty/xxhash.h"

#include "raylib.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <list>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

Ps2TexReplaceSettings &ps2TexReplaceSettings()
{
    static Ps2TexReplaceSettings s;
    return s;
}

namespace ps2texrep
{
namespace
{
    namespace fs = std::filesystem;
    constexpr uint32_t kVramMask = 0x3FFFFFu;

    // ------------------------------------------------------------ formatos (m_psm do PCSX2)
    bool supportedPsm(uint32_t psm)
    {
        switch (psm)
        {
        case GS_PSM_CT32: case GS_PSM_CT24: case GS_PSM_CT16: case GS_PSM_CT16S:
        case GS_PSM_T8: case GS_PSM_T4: case GS_PSM_T8H: case GS_PSM_T4HL: case GS_PSM_T4HH:
            return true;
        default:
            return false;
        }
    }
    uint32_t palSize(uint32_t psm)
    {
        if (psm == GS_PSM_T8 || psm == GS_PSM_T8H)
            return 256u;
        if (psm == GS_PSM_T4 || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH)
            return 16u;
        return 0u;
    }
    // fmt > 0 do PCSX2: 24 e 16 bits (o TEXA entra na chave)
    bool texaInKey(uint32_t psm) { return psm == GS_PSM_CT24 || psm == GS_PSM_CT16 || psm == GS_PSM_CT16S; }
    // fmsk == 0xFFFFFFFF: os blocos crus podem ir direto para o hash
    bool fullMask(uint32_t psm) { return psm == GS_PSM_CT32 || psm == GS_PSM_T8 || psm == GS_PSM_T4; }
    void blockSize(uint32_t psm, int &bx, int &by)
    {
        switch (psm)
        {
        case GS_PSM_CT16: case GS_PSM_CT16S: bx = 16; by = 8; break;
        case GS_PSM_T8: bx = 16; by = 16; break;
        case GS_PSM_T4: bx = 32; by = 16; break;
        default: bx = 8; by = 8; break;
        }
    }

    // ------------------------------------------------------------ SourceRegion
    struct Region
    {
        bool hx = false, hy = false;
        int minx = 0, maxx = 0, miny = 0, maxy = 0;
        bool any() const { return hx || hy; }
        uint32_t w() const { return hx ? static_cast<uint16_t>(maxx - minx) : 0u; }
        uint32_t h() const { return hy ? static_cast<uint16_t>(maxy - miny) : 0u; }
        void setX(int a, int b) { hx = true; minx = a; maxx = b; }
        void setY(int a, int b) { hy = true; miny = a; maxy = b; }
        Region forMip(uint32_t level) const
        {
            Region r;
            if (hx)
            {
                const int nx = minx >> level;
                r.setX(nx, nx + std::max((maxx - minx) >> level, 1));
            }
            if (hy)
            {
                const int ny = miny >> level;
                r.setY(ny, ny + std::max((maxy - miny) >> level, 1));
            }
            return r;
        }
    };

    // SourceRegion::Create(TEX0, CLAMP)
    Region regionFromClamp(uint32_t tw, uint32_t th, uint64_t clamp)
    {
        Region r;
        const uint32_t wms = static_cast<uint32_t>(clamp & 3u), wmt = static_cast<uint32_t>((clamp >> 2) & 3u);
        const uint32_t minu = static_cast<uint32_t>((clamp >> 4) & 0x3FFu), maxu = static_cast<uint32_t>((clamp >> 14) & 0x3FFu);
        const uint32_t minv = static_cast<uint32_t>((clamp >> 24) & 0x3FFu), maxv = static_cast<uint32_t>((clamp >> 34) & 0x3FFu);
        const uint32_t W = 1u << tw, H = 1u << th;
        if (wms == 2u && maxu >= minu)
        {
            const uint32_t rw = maxu - minu + 1u;
            if (rw < W || maxu >= W)
                r.setX(static_cast<int>(minu), static_cast<int>(maxu + 1u));
        }
        else if (wms == 3u && minu != 0u)
        {
            const uint32_t rw = ((minu | maxu) - maxu) + 1u;
            if (rw < W || (maxu != 0u && rw <= W))
                r.setX(static_cast<int>(maxu), static_cast<int>((minu | maxu) + 1u));
        }
        if (wmt == 2u && maxv >= minv)
        {
            const uint32_t rh = maxv - minv + 1u;
            if (rh < H || maxv >= H)
                r.setY(static_cast<int>(minv), static_cast<int>(maxv + 1u));
        }
        else if (wmt == 3u && minv != 0u)
        {
            const uint32_t rh = ((minv | maxv) - maxv) + 1u;
            if (rh < H || (maxv != 0u && rh <= H))
                r.setY(static_cast<int>(maxv), static_cast<int>((minv | maxv) + 1u));
        }
        return r;
    }

    // ------------------------------------------------------------ leitura da VRAM
    struct Level
    {
        uint32_t tbp = 0, tbw = 0, tw = 0, th = 0;
    };

    inline uint32_t rd32(const uint8_t *vram, uint32_t a)
    {
        uint32_t v;
        std::memcpy(&v, vram + (a & kVramMask & ~3u), 4u);
        return v;
    }
    inline uint32_t rd16(const uint8_t *vram, uint32_t a)
    {
        uint16_t v;
        std::memcpy(&v, vram + (a & kVramMask & ~1u), 2u);
        return v;
    }

    // Endereco (bytes) do bloco de 256 bytes do texel (x, y) na origem de um bloco.
    uint32_t blockAddr(uint32_t psm, const Level &l, uint32_t x, uint32_t y)
    {
        switch (psm)
        {
        case GS_PSM_T8: return GSPSMT8::addrPSMT8(l.tbp, l.tbw, x, y) & kVramMask;
        case GS_PSM_T4: return (GSPSMT4::addrPSMT4(l.tbp, l.tbw, x, y) >> 1u) & kVramMask;
        default: return GSPSMCT32::addrPSMCT32(l.tbp, l.tbw, x, y) & kVramMask;
        }
    }

    // O que rtx (direto) ou rtxP (paletizado) do PCSX2 escreve para o texel: 1 byte de indice ou um u32 RGBA.
    uint32_t expandTexel(const uint8_t *vram, uint32_t psm, const Level &l, uint32_t x, uint32_t y, uint32_t ta0, uint32_t ta1, bool aem)
    {
        switch (psm)
        {
        case GS_PSM_T8:
            return vram[GSPSMT8::addrPSMT8(l.tbp, l.tbw, x, y) & kVramMask];
        case GS_PSM_T4:
        {
            const uint32_t a = GSPSMT4::addrPSMT4(l.tbp, l.tbw, x, y);
            return (vram[(a >> 1u) & kVramMask] >> ((a & 1u) * 4u)) & 0x0Fu;
        }
        case GS_PSM_T8H: return rd32(vram, GSPSMCT32::addrPSMCT32(l.tbp, l.tbw, x, y)) >> 24u;
        case GS_PSM_T4HL: return (rd32(vram, GSPSMCT32::addrPSMCT32(l.tbp, l.tbw, x, y)) >> 24u) & 0x0Fu;
        case GS_PSM_T4HH: return rd32(vram, GSPSMCT32::addrPSMCT32(l.tbp, l.tbw, x, y)) >> 28u;
        case GS_PSM_CT32: return rd32(vram, GSPSMCT32::addrPSMCT32(l.tbp, l.tbw, x, y));
        case GS_PSM_CT24:
        {
            const uint32_t c = rd32(vram, GSPSMCT32::addrPSMCT32(l.tbp, l.tbw, x, y)) & 0x00FFFFFFu;
            return c | ((aem && c == 0u) ? 0u : (ta0 << 24));
        }
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        {
            const uint32_t p = psm == GS_PSM_CT16 ? rd16(vram, GSPSMCT16::addrPSMCT16(l.tbp, l.tbw, x, y))
                                                  : rd16(vram, GSPSMCT16::addrPSMCT16S(l.tbp, l.tbw, x, y));
            const uint32_t rgb = ((p & 0x1Fu) << 3) | (((p >> 5) & 0x1Fu) << 11) | (((p >> 10) & 0x1Fu) << 19);
            const uint32_t a = (p & 0x8000u) ? ta1 : ((aem && rgb == 0u) ? 0u : ta0);
            return rgb | (a << 24);
        }
        default:
            return 0u;
        }
    }

    // HashTextureLevel do PCSX2
    void hashLevel(XXH3_state_t &st, const uint8_t *vram, uint32_t psm, const Level &l, const Region &region, uint32_t ta0, uint32_t ta1,
                   bool aem, std::vector<uint8_t> &temp)
    {
        int bsx, bsy;
        blockSize(psm, bsx, bsy);
        const int tw = region.hx ? static_cast<int>(region.w()) : (1 << l.tw);
        const int th = region.hy ? static_cast<int>(region.h()) : (1 << l.th);
        const int rl = region.hx ? region.minx : 0, rt = region.hy ? region.miny : 0;
        const int rr = region.hx ? region.maxx : tw, rb = region.hy ? region.maxy : th;
        const int bl = rl & ~(bsx - 1), bt = rt & ~(bsy - 1);
        const int br = (rr + bsx - 1) & ~(bsx - 1), bb = (rb + bsy - 1) & ~(bsy - 1);
        const int maxX = region.hx ? region.maxx : 0, minY = region.hy ? region.miny : 0;
        if (tw <= 0 || th <= 0)
            return;

        if (tw < bsx || th < bsy || !fullMask(psm) || maxX > 0 || minY > 0)
        {
            const bool palette = palSize(psm) > 0u;
            const uint32_t bpp = palette ? 1u : 4u;
            const uint32_t pitch = static_cast<uint32_t>(br - bl) * bpp;
            temp.resize(static_cast<size_t>(pitch) * static_cast<size_t>(bb - bt));
            for (int y = bt; y < bb; ++y)
            {
                uint8_t *row = temp.data() + static_cast<size_t>(y - bt) * pitch;
                for (int x = bl; x < br; ++x)
                {
                    const uint32_t v = expandTexel(vram, psm, l, static_cast<uint32_t>(x), static_cast<uint32_t>(y), ta0, ta1, aem);
                    if (palette)
                        row[x - bl] = static_cast<uint8_t>(v);
                    else
                        std::memcpy(row + static_cast<size_t>(x - bl) * 4u, &v, 4u);
                }
            }
            // como no PCSX2: a coluna inicial entra em bytes, sem multiplicar pelos 4 bytes do texel
            const uint8_t *ptr = temp.data() + static_cast<size_t>(pitch) * static_cast<size_t>(rt - bt) + static_cast<size_t>(rl - bl);
            const size_t rowSize = static_cast<size_t>(tw) * bpp;
            for (int y = 0; y < th; ++y, ptr += pitch)
                XXH3_64bits_update(&st, ptr, rowSize);
        }
        else
        {
            for (int y = bt; y < bb; y += bsy)
                for (int x = bl; x < br; x += bsx)
                    XXH3_64bits_update(&st, vram + blockAddr(psm, l, static_cast<uint32_t>(x), static_cast<uint32_t>(y)), 256u);
        }
    }

    // GSClut::Read32 -> m_buff32
    uint64_t clutHash(const Request &r)
    {
        const uint32_t n = palSize(r.psm);
        uint32_t pal[256];
        if (r.cpsm == GS_PSM_CT32 || r.cpsm == GS_PSM_CT24)
        {
            const uint32_t off = (r.csa & 15u) << 4;
            for (uint32_t i = 0; i < n; i += 16u)
            {
                const uint32_t base = n == 256u ? std::min(i + off, 240u) : off;
                for (uint32_t j = 0; j < 16u; ++j)
                    pal[i + j] = static_cast<uint32_t>(r.clut[base + j]) | (static_cast<uint32_t>(r.clut[base + j + 256u]) << 16);
            }
        }
        else
        {
            const uint32_t base = r.csa << 4;
            for (uint32_t i = 0; i < n; ++i)
            {
                const uint32_t p = r.clut[(base + i) & 511u];
                const uint32_t a = (p & 0x8000u) ? r.ta1 : ((r.aem && p == 0u) ? 0u : r.ta0);
                pal[i] = ((p & 0x1Fu) << 3) | (((p >> 5) & 0x1Fu) << 11) | (((p >> 10) & 0x1Fu) << 19) | (a << 24);
            }
        }
        return XXH3_64bits(pal, n * sizeof(uint32_t));
    }

    // GetTex0Layer
    Level mipLevel(const Request &r, uint32_t lod)
    {
        Level l{r.tbp0, r.tbw, r.tw, r.th};
        const uint64_t m = lod <= 3u ? r.miptbp1 : r.miptbp2;
        const uint32_t sh = ((lod - 1u) % 3u) * 20u;
        l.tbp = static_cast<uint32_t>((m >> sh) & 0x3FFFu);
        l.tbw = static_cast<uint32_t>((m >> (sh + 14u)) & 0x3Fu);
        l.th = r.th <= lod ? 1u : r.th - lod;
        l.tw = r.tw <= lod ? 1u : r.tw - lod;
        return l;
    }

    uint64_t texHash(const Request &r, const Region &region, uint32_t mips, std::vector<uint8_t> &temp)
    {
        XXH3_state_t st;
        XXH3_64bits_reset(&st);
        const Level base{r.tbp0, r.tbw, r.tw, r.th};
        hashLevel(st, r.vram, r.psm, base, region, r.ta0, r.ta1, r.aem, temp);
        for (uint32_t i = 1; i <= mips; ++i)
            hashLevel(st, r.vram, r.psm, mipLevel(r, i), region.forMip(i), r.ta0, r.ta1, r.aem, temp);
        return XXH3_64bits_digest(&st);
    }

    // ------------------------------------------------------------ nomes
    inline uint64_t pairKey(uint64_t a, uint64_t b) { return a ^ (b * 0x9E3779B97F4A7C15ull) ^ (b >> 29); }
    inline uint32_t shapeOf(uint32_t bits) { return bits & 0x3FFFu; } // PSM, TW, TH (mesma posicao nos nomes antigos)
    inline uint32_t dimsKey(uint32_t w, uint32_t h) { return (w & 0xFFFFu) | (h << 16); }

    std::string dumpName(uint64_t tex0, uint64_t clut, bool palette, const Region &rg, uint32_t bits)
    {
        char buf[96];
        const unsigned long long a = tex0, b = clut;
        if (rg.any())
        {
            if (palette)
                std::snprintf(buf, sizeof(buf), "%llx-%llx-r%ux%u-%08x", a, b, rg.w(), rg.h(), bits);
            else
                std::snprintf(buf, sizeof(buf), "%llx-r%ux%u-%08x", a, rg.w(), rg.h(), bits);
        }
        else if (palette)
            std::snprintf(buf, sizeof(buf), "%llx-%llx-%08x", a, b, bits);
        else
            std::snprintf(buf, sizeof(buf), "%llx-%08x", a, bits);
        return buf;
    }

    // ParseReplacementName, na mesma ordem
    bool parseName(const std::string &stem, uint64_t &tex0, uint64_t &clut, uint32_t &rw, uint32_t &rh, uint32_t &bits)
    {
        const char *s = stem.c_str();
        const int len = static_cast<int>(stem.size());
        unsigned long long a = 0, b = 0, oldr = 0;
        unsigned w = 0, h = 0, bt = 0;
        int n = -1;
        tex0 = clut = 0;
        rw = rh = 0;
        auto oldRegion = [&](unsigned long long v)
        {
            const int minx = static_cast<int16_t>(v & 0xFFFFu), maxx = static_cast<int16_t>((v >> 16) & 0xFFFFu);
            const int miny = static_cast<int16_t>((v >> 32) & 0xFFFFu), maxy = static_cast<int16_t>((v >> 48) & 0xFFFFu);
            rw = static_cast<uint16_t>(maxx - minx);
            rh = static_cast<uint16_t>(maxy - miny);
        };
        if ((n = -1, std::sscanf(s, "%llx-%llx-r%ux%u-%x%n", &a, &b, &w, &h, &bt, &n) == 5 && n == len))
        {
            tex0 = a; clut = b; rw = w; rh = h;
        }
        else if ((n = -1, std::sscanf(s, "%llx-r%ux%u-%x%n", &a, &w, &h, &bt, &n) == 4 && n == len))
        {
            tex0 = a; rw = w; rh = h;
        }
        else if ((n = -1, std::sscanf(s, "%llx-%llx-r%llx-%x%n", &a, &b, &oldr, &bt, &n) == 4 && n == len))
        {
            tex0 = a; clut = b; oldRegion(oldr);
        }
        else if ((n = -1, std::sscanf(s, "%llx-r%llx-%x%n", &a, &oldr, &bt, &n) == 3 && n == len))
        {
            tex0 = a; oldRegion(oldr);
        }
        else if ((n = -1, std::sscanf(s, "%llx-%llx-%x%n", &a, &b, &bt, &n) == 3 && n == len))
        {
            tex0 = a; clut = b;
        }
        else if ((n = -1, std::sscanf(s, "%llx-%x%n", &a, &bt, &n) == 2 && n == len))
        {
            tex0 = a;
        }
        else
            return false;
        bits = bt;
        return true;
    }

    // ------------------------------------------------------------ indice do pacote
    struct Index
    {
        std::unordered_map<uint64_t, std::string> byPair;
        std::unordered_map<uint32_t, std::vector<uint32_t>> shapes; // PSM/TW/TH -> tamanhos de regiao (0 = sem)
        std::unordered_set<std::string> names;                      // nomes (sem extensao), para nao gravar dump por cima
        std::string root, serial;
    };
    std::mutex g_indexMtx;
    std::shared_ptr<const Index> g_index;
    std::atomic<size_t> g_indexCount{0};
    std::atomic<bool> g_indexBuilt{false};
    std::atomic<uint64_t> g_replaced{0}, g_dumped{0};

    std::string serialFromElf()
    {
        if (const char *e = std::getenv("PS2_TEXTURES_SERIAL"); e && e[0])
            return e;
        std::string n = PS2Runtime::getIoPaths().elfPath.filename().string();
        for (char &c : n)
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        // SLES_556.05 -> SLES-55605, como o PCSX2 mostra o serial do disco
        if (n.size() == 11 && n[4] == '_' && n[8] == '.')
            return n.substr(0, 4) + "-" + n.substr(5, 3) + n.substr(9, 2);
        return n;
    }

    fs::path texturesRoot()
    {
        if (const char *e = std::getenv("PS2_TEXTURES_DIR"); e && e[0])
            return fs::path(e);
        return PS2Runtime::getIoPaths().elfDirectory / "textures";
    }

    std::shared_ptr<const Index> buildIndex()
    {
        auto idx = std::make_shared<Index>();
        idx->serial = serialFromElf();
        const fs::path dir = texturesRoot() / idx->serial;
        idx->root = dir.string();
        std::error_code ec;
        fs::create_directories(dir / "replacements", ec);
        size_t skipped = 0;
        // tudo dentro da pasta do serial, recursivo (os pacotes costumam vir com subpastas), menos dumps/
        for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end; it != end && !ec; it.increment(ec))
        {
            if (it->is_directory(ec))
            {
                if (it.depth() == 0 && it->path().filename() == "dumps")
                    it.disable_recursion_pending();
                continue;
            }
            std::string ext = it->path().extension().string();
            for (char &c : ext)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (ext != ".png" && ext != ".dds")
                continue;
            const std::string stem = it->path().stem().string();
            uint64_t a, b;
            uint32_t rw, rh, bits;
            if (!parseName(stem, a, b, rw, rh, bits))
            {
                ++skipped;
                continue;
            }
            if (idx->byPair.emplace(pairKey(a, b), it->path().string()).second)
            {
                auto &v = idx->shapes[shapeOf(bits)];
                const uint32_t d = dimsKey(rw, rh);
                if (std::find(v.begin(), v.end(), d) == v.end())
                    v.push_back(d);
            }
            idx->names.insert(stem);
        }
        std::fprintf(stderr, "[texreplace] %zu texturas em %s (%zu nomes fora do padrao do PCSX2)\n", idx->byPair.size(), idx->root.c_str(),
                     skipped);
        return idx;
    }

    std::shared_ptr<const Index> packIndex()
    {
        std::lock_guard<std::mutex> lk(g_indexMtx);
        if (!g_index)
        {
            g_index = buildIndex();
            g_indexCount = g_index->byPair.size();
            g_indexBuilt = true;
        }
        return g_index;
    }

    // ------------------------------------------------------------ imagens
    struct Img
    {
        uint32_t w = 0, h = 0;
        std::vector<uint32_t> px; // RGBA8, alfa na escala do PS2 (0x80 = opaco), como o PCSX2 le
    };

    void rgb565(uint32_t c, uint32_t &r, uint32_t &g, uint32_t &b)
    {
        r = (c >> 11) & 31u; g = (c >> 5) & 63u; b = c & 31u;
        r = (r << 3) | (r >> 2); g = (g << 2) | (g >> 4); b = (b << 3) | (b >> 2);
    }
    // BC1 (cor + alfa de 1 bit no DXT1), BC2 e BC3; saida RGBA8
    void decodeBc(const uint8_t *src, uint32_t w, uint32_t h, int fmt, std::vector<uint32_t> &out)
    {
        out.assign(static_cast<size_t>(w) * h, 0u);
        const bool bc1 = fmt == PIXELFORMAT_COMPRESSED_DXT1_RGB || fmt == PIXELFORMAT_COMPRESSED_DXT1_RGBA;
        const size_t blk = bc1 ? 8u : 16u;
        const uint32_t bw = (w + 3u) / 4u, bh = (h + 3u) / 4u;
        for (uint32_t by = 0; by < bh; ++by)
            for (uint32_t bx = 0; bx < bw; ++bx)
            {
                const uint8_t *b = src + (static_cast<size_t>(by) * bw + bx) * blk;
                uint32_t alpha[16];
                for (uint32_t &a : alpha)
                    a = 255u;
                const uint8_t *cb = b;
                if (fmt == PIXELFORMAT_COMPRESSED_DXT3_RGBA)
                {
                    for (int i = 0; i < 16; ++i)
                        alpha[i] = ((b[i >> 1] >> ((i & 1) * 4)) & 15u) * 17u;
                    cb = b + 8;
                }
                else if (fmt == PIXELFORMAT_COMPRESSED_DXT5_RGBA)
                {
                    const uint32_t a0 = b[0], a1 = b[1];
                    uint32_t ap[8] = {a0, a1};
                    if (a0 > a1)
                        for (uint32_t i = 1; i < 7; ++i)
                            ap[i + 1] = ((7u - i) * a0 + i * a1) / 7u;
                    else
                    {
                        for (uint32_t i = 1; i < 5; ++i)
                            ap[i + 1] = ((5u - i) * a0 + i * a1) / 5u;
                        ap[6] = 0u;
                        ap[7] = 255u;
                    }
                    uint64_t bitsA = 0;
                    for (int i = 0; i < 6; ++i)
                        bitsA |= static_cast<uint64_t>(b[2 + i]) << (8 * i);
                    for (int i = 0; i < 16; ++i)
                        alpha[i] = ap[(bitsA >> (3 * i)) & 7u];
                    cb = b + 8;
                }
                const uint32_t c0 = cb[0] | (cb[1] << 8), c1 = cb[2] | (cb[3] << 8);
                uint32_t r[4], g[4], bl[4], a[4] = {255u, 255u, 255u, 255u};
                rgb565(c0, r[0], g[0], bl[0]);
                rgb565(c1, r[1], g[1], bl[1]);
                if (!bc1 || c0 > c1)
                {
                    r[2] = (2u * r[0] + r[1]) / 3u; g[2] = (2u * g[0] + g[1]) / 3u; bl[2] = (2u * bl[0] + bl[1]) / 3u;
                    r[3] = (r[0] + 2u * r[1]) / 3u; g[3] = (g[0] + 2u * g[1]) / 3u; bl[3] = (bl[0] + 2u * bl[1]) / 3u;
                }
                else
                {
                    r[2] = (r[0] + r[1]) / 2u; g[2] = (g[0] + g[1]) / 2u; bl[2] = (bl[0] + bl[1]) / 2u;
                    r[3] = g[3] = bl[3] = 0u;
                    a[3] = 0u;
                }
                const uint32_t idx = cb[4] | (cb[5] << 8) | (cb[6] << 16) | (static_cast<uint32_t>(cb[7]) << 24);
                for (int i = 0; i < 16; ++i)
                {
                    const uint32_t x = bx * 4u + (i & 3), y = by * 4u + (i >> 2);
                    if (x >= w || y >= h)
                        continue;
                    const uint32_t k = (idx >> (2 * i)) & 3u;
                    const uint32_t av = bc1 ? a[k] : alpha[i];
                    out[static_cast<size_t>(y) * w + x] = r[k] | (g[k] << 8) | (bl[k] << 16) | (av << 24);
                }
            }
    }

    bool decodeFile(const std::string &path, Img &out)
    {
        Image im = LoadImage(path.c_str());
        if (!im.data || im.width <= 0 || im.height <= 0)
        {
            UnloadImage(im);
            return false;
        }
        out.w = static_cast<uint32_t>(im.width);
        out.h = static_cast<uint32_t>(im.height);
        const size_t n = static_cast<size_t>(out.w) * out.h;
        bool ok = true;
        if (im.format >= PIXELFORMAT_COMPRESSED_DXT1_RGB)
        {
            if (im.format <= PIXELFORMAT_COMPRESSED_DXT5_RGBA)
                decodeBc(static_cast<const uint8_t *>(im.data), out.w, out.h, im.format, out.px);
            else
            {
                std::fprintf(stderr, "[texreplace] formato comprimido %d nao suportado (use PNG, DDS sem compressao ou BC1-BC3): %s\n",
                             im.format, path.c_str());
                ok = false;
            }
        }
        else if (im.format == PIXELFORMAT_UNCOMPRESSED_R8G8B8)
        {
            // PNG sem alfa: opaco na escala do PS2, como o loader do PCSX2
            out.px.resize(n);
            const uint8_t *s = static_cast<const uint8_t *>(im.data);
            for (size_t i = 0; i < n; ++i)
                out.px[i] = s[i * 3] | (s[i * 3 + 1] << 8) | (s[i * 3 + 2] << 16) | 0x80000000u;
        }
        else
        {
            if (im.format != PIXELFORMAT_UNCOMPRESSED_R8G8B8A8)
                ImageFormat(&im, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
            out.px.resize(n);
            std::memcpy(out.px.data(), im.data, n * 4u);
        }
        UnloadImage(im);
        return ok;
    }

    // ultimas imagens decodificadas (a mesma substituicao serve varias texturas do cache do backend)
    std::mutex g_imgMtx;
    std::list<std::pair<std::string, std::shared_ptr<const Img>>> g_imgLru;
    std::unordered_map<std::string, decltype(g_imgLru)::iterator> g_imgMap;
    size_t g_imgBytes = 0;

    std::shared_ptr<const Img> loadImage(const std::string &path)
    {
        {
            std::lock_guard<std::mutex> lk(g_imgMtx);
            auto it = g_imgMap.find(path);
            if (it != g_imgMap.end())
            {
                g_imgLru.splice(g_imgLru.begin(), g_imgLru, it->second);
                return it->second->second;
            }
        }
        auto img = std::make_shared<Img>();
        if (!decodeFile(path, *img))
            return nullptr;
        static const size_t s_budget = []
        {
            const char *e = std::getenv("PS2_TEXREPLACE_CACHE_MB");
            const int v = e ? std::atoi(e) : 0;
            return static_cast<size_t>(v > 0 ? v : 256) << 20;
        }();
        std::lock_guard<std::mutex> lk(g_imgMtx);
        if (g_imgMap.find(path) == g_imgMap.end())
        {
            g_imgLru.emplace_front(path, img);
            g_imgMap[path] = g_imgLru.begin();
            g_imgBytes += img->px.size() * 4u;
            while (g_imgBytes > s_budget && g_imgLru.size() > 1u)
            {
                g_imgBytes -= g_imgLru.back().second->px.size() * 4u;
                g_imgMap.erase(g_imgLru.back().first);
                g_imgLru.pop_back();
            }
        }
        return img;
    }

    // ------------------------------------------------------------ trabalhos em threads
    struct Job
    {
        uint64_t id = 0;
        bool dump = false;
        std::string path;
        int x0 = 0, y0 = 0, x1 = 0, y1 = 0; // retangulo da regiao na textura da GS
        uint32_t texW = 0, texH = 0;
        std::vector<uint32_t> orig; // textura original (texW x texH) quando a regiao nao cobre tudo; o dump
    };

    struct Pool
    {
        std::mutex m;
        std::condition_variable cv;
        std::deque<Job> q;
        std::unordered_map<uint64_t, Ready> done;
        std::unordered_set<uint64_t> failed, cancelled;
        uint64_t nextId = 1;
    };
    Pool *g_pool = nullptr; // nunca destruido: as threads ficam soltas ate o fim do processo
    std::once_flag g_poolOnce;

    // Monta a textura final: (texW x k) x (texH x k), a regiao com a imagem nova, o resto com a original ampliada.
    bool compose(const Job &j, const Img &img, Ready &out)
    {
        const int rgw = j.x1 - j.x0, rgh = j.y1 - j.y0;
        if (rgw <= 0 || rgh <= 0 || img.w == 0u || img.h == 0u)
            return false;
        const double kx = static_cast<double>(img.w) / rgw, ky = static_cast<double>(img.h) / rgh;
        const int kmax = std::max(1, std::min(8, 8192 / static_cast<int>(std::max(j.texW, j.texH))));
        const int k = std::clamp(static_cast<int>(std::lround(std::max(kx, ky))), 1, kmax);
        const uint32_t W = j.texW * static_cast<uint32_t>(k), H = j.texH * static_cast<uint32_t>(k);
        out.w = W;
        out.h = H;
        out.scale = k;
        const bool full = j.x0 <= 0 && j.y0 <= 0 && j.x1 >= static_cast<int>(j.texW) && j.y1 >= static_cast<int>(j.texH);
        if (full && j.x0 == 0 && j.y0 == 0 && img.w == W && img.h == H)
        {
            out.px = img.px;
            return true;
        }
        out.px.assign(static_cast<size_t>(W) * H, 0u);
        if (!full && j.orig.size() >= static_cast<size_t>(j.texW) * j.texH)
            for (uint32_t y = 0; y < H; ++y)
            {
                const uint32_t *src = j.orig.data() + static_cast<size_t>(y / k) * j.texW;
                uint32_t *dst = out.px.data() + static_cast<size_t>(y) * W;
                for (uint32_t x = 0; x < W; ++x)
                    dst[x] = src[x / k];
            }
        const int DX = j.x0 * k, DY = j.y0 * k, DW = rgw * k, DH = rgh * k;
        const bool exact = img.w == static_cast<uint32_t>(DW) && img.h == static_cast<uint32_t>(DH);
        const double sx = static_cast<double>(img.w) / DW, sy = static_cast<double>(img.h) / DH;
        for (int dy = std::max(0, -DY); dy < DH && DY + dy < static_cast<int>(H); ++dy)
        {
            uint32_t *dst = out.px.data() + static_cast<size_t>(DY + dy) * W;
            if (exact)
            {
                const uint32_t *src = img.px.data() + static_cast<size_t>(dy) * img.w;
                for (int dx = std::max(0, -DX); dx < DW && DX + dx < static_cast<int>(W); ++dx)
                    dst[DX + dx] = src[dx];
                continue;
            }
            const double fy = std::clamp((dy + 0.5) * sy - 0.5, 0.0, static_cast<double>(img.h - 1u));
            const uint32_t y0 = static_cast<uint32_t>(fy), y1 = std::min(y0 + 1u, img.h - 1u);
            const double wy = fy - y0;
            for (int dx = std::max(0, -DX); dx < DW && DX + dx < static_cast<int>(W); ++dx)
            {
                const double fx = std::clamp((dx + 0.5) * sx - 0.5, 0.0, static_cast<double>(img.w - 1u));
                const uint32_t x0 = static_cast<uint32_t>(fx), x1 = std::min(x0 + 1u, img.w - 1u);
                const double wx = fx - x0;
                const uint32_t c00 = img.px[static_cast<size_t>(y0) * img.w + x0], c10 = img.px[static_cast<size_t>(y0) * img.w + x1];
                const uint32_t c01 = img.px[static_cast<size_t>(y1) * img.w + x0], c11 = img.px[static_cast<size_t>(y1) * img.w + x1];
                uint32_t c = 0;
                for (int s = 0; s < 32; s += 8)
                {
                    const double top = ((c00 >> s) & 255u) * (1.0 - wx) + ((c10 >> s) & 255u) * wx;
                    const double bot = ((c01 >> s) & 255u) * (1.0 - wx) + ((c11 >> s) & 255u) * wx;
                    c |= static_cast<uint32_t>(std::lround(top * (1.0 - wy) + bot * wy)) << s;
                }
                dst[DX + dx] = c;
            }
        }
        return true;
    }

    void worker(Pool *p)
    {
        for (;;)
        {
            Job j;
            {
                std::unique_lock<std::mutex> lk(p->m);
                p->cv.wait(lk, [&] { return !p->q.empty(); });
                j = std::move(p->q.front());
                p->q.pop_front();
                if (!j.dump && p->cancelled.erase(j.id))
                    continue;
            }
            if (j.dump)
            {
                Image im{};
                im.data = j.orig.data();
                im.width = static_cast<int>(j.texW);
                im.height = static_cast<int>(j.texH);
                im.mipmaps = 1;
                im.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
                if (ExportImage(im, j.path.c_str()))
                    ++g_dumped;
                continue;
            }
            Ready r;
            bool ok = false;
            if (auto img = loadImage(j.path))
                ok = compose(j, *img, r);
            else
                std::fprintf(stderr, "[texreplace] nao consegui ler %s\n", j.path.c_str());
            std::lock_guard<std::mutex> lk(p->m);
            if (p->cancelled.erase(j.id))
                continue;
            if (ok)
            {
                p->done.emplace(j.id, std::move(r));
                ++g_replaced;
            }
            else
                p->failed.insert(j.id);
        }
    }

    Pool &pool()
    {
        std::call_once(g_poolOnce, []
        {
            g_pool = new Pool();
            // 2 threads: a CPU fica com a GS, o EE e o IOP
            for (int i = 0; i < 2; ++i)
                std::thread(worker, g_pool).detach();
        });
        return *g_pool;
    }

    std::mutex g_dumpMtx;
    std::unordered_set<std::string> g_dumpedNames;
}

bool active()
{
    const Ps2TexReplaceSettings &s = ps2TexReplaceSettings();
    if (s.dump.load(std::memory_order_relaxed))
        return true;
    if (!s.replace.load(std::memory_order_relaxed))
        return false;
    if (!g_indexBuilt.load(std::memory_order_acquire))
        packIndex();
    return g_indexCount.load(std::memory_order_relaxed) > 0u;
}

uint64_t regionKey(uint64_t clamp, uint32_t tw, uint32_t th)
{
    const Region r = regionFromClamp(tw, th, clamp);
    if (!r.any())
        return 0u;
    return 1u | (static_cast<uint64_t>(r.hx ? r.minx : 0) << 1) | (static_cast<uint64_t>(r.hx ? r.maxx : 0) << 16) |
           (static_cast<uint64_t>(r.hy ? r.miny : 0) << 32) | (static_cast<uint64_t>(r.hy ? r.maxy : 0) << 48);
}

uint64_t submit(const Request &r)
{
    const Ps2TexReplaceSettings &s = ps2TexReplaceSettings();
    const bool doDump = s.dump.load(std::memory_order_relaxed) && !r.movie;
    const bool doRep = s.replace.load(std::memory_order_relaxed);
    if ((!doDump && !doRep) || !r.vram || !r.clut || !supportedPsm(r.psm) || r.tw > 15u || r.th > 15u)
        return 0u;
    const std::shared_ptr<const Index> idx = packIndex();
    const Region region0 = regionFromClamp(r.tw, r.th, r.clamp);
    if ((r.tw > 10u && !region0.hx) || (r.th > 10u && !region0.hy))
        return 0u;

    const bool palette = palSize(r.psm) > 0u;
    const uint32_t bits = (r.psm & 0x3Fu) | (r.tw << 6) | (r.th << 10) |
                          (texaInKey(r.psm) ? ((r.ta0 & 0xFFu) << 15) | ((r.aem ? 1u : 0u) << 23) | ((r.ta1 & 0xFFu) << 24) : 0u);
    const std::vector<uint32_t> *shapes = nullptr;
    if (doRep)
    {
        auto it = idx->shapes.find(shapeOf(bits));
        if (it != idx->shapes.end())
            shapes = &it->second;
    }
    if (!shapes && !doDump)
        return 0u;
    auto hasDims = [&](uint32_t w, uint32_t h) { return shapes && std::find(shapes->begin(), shapes->end(), dimsKey(w, h)) != shapes->end(); };

    thread_local std::vector<uint8_t> temp;
    const uint64_t ch = palette ? clutHash(r) : 0u;
    const std::string *found = nullptr;
    Region foundRegion;
    auto tryHash = [&](uint64_t h, const Region &rg)
    {
        if (found)
            return;
        auto it = idx->byPair.find(pairKey(h, ch));
        if (it != idx->byPair.end())
        {
            found = &it->second;
            foundRegion = rg;
        }
    };

    // 1) base com a regiao do CLAMP (tambem o nome do dump)
    uint64_t baseHash = 0;
    if (doDump || hasDims(region0.w(), region0.h()))
    {
        baseHash = texHash(r, region0, 0u, temp);
        if (shapes)
            tryHash(baseHash, region0);
    }
    if (shapes && !found)
    {
        // 2) com a cadeia de mipmaps (HWMipmap do PCSX2), quando o desenho usa mipmap
        const uint32_t mxl = std::min<uint32_t>(static_cast<uint32_t>((r.tex1 >> 2) & 7u), 6u);
        const uint32_t mmin = static_cast<uint32_t>((r.tex1 >> 6) & 7u);
        if (mxl > 0u && mmin >= 2u && mmin <= 5u && hasDims(region0.w(), region0.h()))
            tryHash(texHash(r, region0, mxl, temp), region0);
        // 3) a regiao que o PCSX2 tira da ultima transferencia (CLAMP simples, 0..L x 0..A menor que a textura)
        const uint32_t wms = static_cast<uint32_t>(r.clamp & 3u), wmt = static_cast<uint32_t>((r.clamp >> 2) & 3u);
        if (!found && !region0.any() && wms == 1u && wmt == 1u)
        {
            int tries = 0;
            for (uint32_t d : *shapes)
            {
                const uint32_t w = d & 0xFFFFu, h = d >> 16;
                if (w == 0u || h == 0u || w >= (1u << r.tw) || h >= (1u << r.th) || ++tries > 16)
                    continue;
                Region rg;
                rg.setX(0, static_cast<int>(w));
                rg.setY(0, static_cast<int>(h));
                tryHash(texHash(r, rg, 0u, temp), rg);
                if (found)
                    break;
            }
        }
    }

    if (doDump && r.rgba && r.w && r.h)
    {
        const std::string name = dumpName(baseHash, ch, palette, region0, bits);
        bool fresh = false;
        {
            std::lock_guard<std::mutex> lk(g_dumpMtx);
            fresh = g_dumpedNames.insert(name).second;
        }
        if (fresh && !idx->names.count(name))
        {
            const fs::path dir = fs::path(idx->root) / "dumps";
            std::error_code ec;
            fs::create_directories(dir, ec);
            const fs::path file = dir / (name + ".png");
            if (!fs::exists(file, ec))
            {
                // o retangulo da regiao (o PCSX2 grava so ele), dentro do que a textura decodificada tem
                const int x0 = region0.hx ? std::min<int>(region0.minx, static_cast<int>(r.w)) : 0;
                const int y0 = region0.hy ? std::min<int>(region0.miny, static_cast<int>(r.h)) : 0;
                const int x1 = region0.hx ? std::min<int>(region0.maxx, static_cast<int>(r.w)) : static_cast<int>(r.w);
                const int y1 = region0.hy ? std::min<int>(region0.maxy, static_cast<int>(r.h)) : static_cast<int>(r.h);
                if (x1 > x0 && y1 > y0)
                {
                    Job j;
                    j.dump = true;
                    j.path = file.string();
                    j.texW = static_cast<uint32_t>(x1 - x0);
                    j.texH = static_cast<uint32_t>(y1 - y0);
                    j.orig.resize(static_cast<size_t>(j.texW) * j.texH);
                    for (int y = y0; y < y1; ++y)
                        std::memcpy(j.orig.data() + static_cast<size_t>(y - y0) * j.texW, r.rgba + static_cast<size_t>(y) * r.w + x0,
                                    j.texW * 4u);
                    Pool &p = pool();
                    std::lock_guard<std::mutex> lk(p.m);
                    p.q.push_back(std::move(j));
                    p.cv.notify_one();
                }
            }
        }
    }

    if (!found || !doRep)
        return 0u;
    Job j;
    j.path = *found;
    j.x0 = foundRegion.hx ? foundRegion.minx : 0;
    j.y0 = foundRegion.hy ? foundRegion.miny : 0;
    j.x1 = foundRegion.hx ? foundRegion.maxx : (1 << r.tw);
    j.y1 = foundRegion.hy ? foundRegion.maxy : (1 << r.th);
    j.texW = r.w;
    j.texH = r.h;
    const bool full = j.x0 <= 0 && j.y0 <= 0 && j.x1 >= static_cast<int>(r.w) && j.y1 >= static_cast<int>(r.h);
    if (!full && r.rgba)
        j.orig.assign(r.rgba, r.rgba + static_cast<size_t>(r.w) * r.h);
    Pool &p = pool();
    std::lock_guard<std::mutex> lk(p.m);
    j.id = p.nextId++;
    const uint64_t id = j.id;
    p.q.push_back(std::move(j));
    p.cv.notify_one();
    return id;
}

int poll(uint64_t job, Ready &out)
{
    if (!job || !g_pool)
        return -1;
    std::lock_guard<std::mutex> lk(g_pool->m);
    auto it = g_pool->done.find(job);
    if (it != g_pool->done.end())
    {
        out = std::move(it->second);
        g_pool->done.erase(it);
        return 1;
    }
    if (g_pool->failed.erase(job))
        return -1;
    return 0;
}

void cancel(uint64_t job)
{
    if (!job || !g_pool)
        return;
    std::lock_guard<std::mutex> lk(g_pool->m);
    if (g_pool->done.erase(job) || g_pool->failed.erase(job))
        return;
    g_pool->cancelled.insert(job);
}

void rescan()
{
    {
        std::lock_guard<std::mutex> lk(g_indexMtx);
        g_index = buildIndex();
        g_indexCount = g_index->byPair.size();
        g_indexBuilt = true;
    }
    {
        std::lock_guard<std::mutex> lk(g_imgMtx);
        g_imgLru.clear();
        g_imgMap.clear();
        g_imgBytes = 0;
    }
    {
        std::lock_guard<std::mutex> lk(g_dumpMtx);
        g_dumpedNames.clear();
    }
    ++ps2TexReplaceSettings().gen;
}

size_t indexedCount()
{
    packIndex();
    return g_indexCount.load();
}

std::string packDir()
{
    return packIndex()->root;
}

std::string serial()
{
    return packIndex()->serial;
}

uint64_t replacedCount() { return g_replaced.load(); }
uint64_t dumpedCount() { return g_dumped.load(); }
}
