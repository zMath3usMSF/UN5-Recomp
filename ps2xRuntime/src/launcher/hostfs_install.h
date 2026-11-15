// Installs the game in the host-filesystem layout (the way the game runs natively): the disc's files go to the
// install folder as they are, except DATA.CVM, which is opened (CRI ROFS), and its files are extracted to
// DATA\ROFS\ with the gzipped .ccs decompressed. The game then reads everything as loose files ("host0:").
#pragma once

#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

#include "cvm_image.h"
#include "gunzip.h"
#include "iso_install.h"

namespace un5install
{
constexpr const char *kCvmPath = "DATA/DATA.CVM";
constexpr const char *kRofsDir = "DATA/ROFS";

struct InstallProgress
{
    // phase 1 = disc files, 2 = DATA.CVM; done/total in bytes of the phase
    std::function<bool(int phase, uint64_t done, uint64_t total)> cb;
};

inline bool installHostFs(IsoImage &outer, const std::vector<IsoEntry> &files, const std::filesystem::path &dest,
                          const InstallProgress &progress, std::string &err)
{
    namespace fs = std::filesystem;
    const IsoEntry *cvm = nullptr, *elf = nullptr;
    std::vector<IsoEntry> plain;
    for (const IsoEntry &e : files)
    {
        if (iequals(e.path, kCvmPath))
            cvm = &e;
        else
            plain.push_back(e);
        if (iequals(e.path, kElfName))
            elf = &e;
    }
    if (!cvm || !elf)
    {
        err = "the disc has no DATA.CVM or executable";
        return false;
    }

    // 1) everything but the CVM
    if (!extractAll(outer, plain, dest, [&](uint64_t d, uint64_t t) { return progress.cb(1, d, t); }, err))
        return false;

    // 2) the CVM: open it straight from the disc image
    std::vector<uint8_t> exe;
    if (!outer.readBytes(elf->lba, elf->size, exe))
    {
        err = "cannot read the game executable";
        return false;
    }
    CvmSource src;
    const IsoEntry cvmEntry = *cvm;
    if (!src.open([&outer, cvmEntry](uint64_t off, uint32_t n, uint8_t *dst) { return off + n <= cvmEntry.size && outer.readInto(cvmEntry.lba, off, n, dst); }, exe, err))
        return false;
    IsoImage inner;
    if (!inner.openSource([&src](uint32_t lba, uint8_t *out) { return src.read(lba, out); }, err))
    {
        err = "cannot read the DATA.CVM table of contents";
        return false;
    }
    std::vector<IsoEntry> innerFiles;
    if (!inner.listFiles(innerFiles, err))
        return false;
    src.setEndOfToc(inner.dirEnd());

    uint64_t total = 0, done = 0;
    for (const IsoEntry &e : innerFiles)
        total += e.size;
    std::vector<uint8_t> buf(1u << 20), plainData, gz;
    const fs::path rofs = dest / fs::path(kRofsDir);
    for (const IsoEntry &e : innerFiles)
    {
        const fs::path out = rofs / fs::path(e.path);
        std::error_code ec;
        fs::create_directories(out.parent_path(), ec);
        bool wantGz = false;
        {
            const size_t dot = e.path.rfind('.');
            wantGz = dot != std::string::npos && iequals(e.path.substr(dot), ".ccs") && e.size >= 18;
        }
        if (wantGz)
        {
            gz.resize(e.size);
            if (!inner.readInto(e.lba, 0, e.size, gz.data()))
            {
                err = "read error in DATA.CVM: " + e.path;
                return false;
            }
            const std::vector<uint8_t> *data = &gz;
            if (isGzip(gz.data(), gz.size()))
            {
                std::string gerr;
                if (!gunzip(gz, plainData, gerr))
                {
                    err = "cannot decompress " + e.path + ": " + gerr;
                    return false;
                }
                data = &plainData;
            }
            std::ofstream o(out, std::ios::binary | std::ios::trunc);
            if (!o || !o.write(reinterpret_cast<const char *>(data->data()), static_cast<std::streamsize>(data->size())))
            {
                err = "cannot write " + out.string();
                return false;
            }
            done += e.size;
            if (!progress.cb(2, done, total))
            {
                err = "cancelled";
                return false;
            }
            continue;
        }
        std::ofstream o(out, std::ios::binary | std::ios::trunc);
        if (!o)
        {
            err = "cannot write " + out.string();
            return false;
        }
        for (uint64_t pos = 0; pos < e.size;)
        {
            const uint32_t n = static_cast<uint32_t>((std::min<uint64_t>)(buf.size(), e.size - pos));
            if (!inner.readInto(e.lba, pos, n, buf.data()))
            {
                err = "read error in DATA.CVM: " + e.path;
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
            if (!progress.cb(2, done, total))
            {
                err = "cancelled";
                return false;
            }
        }
    }
    return true;
}
} // namespace un5install
