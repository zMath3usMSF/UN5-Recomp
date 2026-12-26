#include "ps2_debug_panel.h"
#include "ps2_video_settings.h"
#include "ps2_ui_lang.h"
#include "ps2_pad_config.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "ps2_log.h"
#include "runtime/ee_scheduler.h"
#include "runtime/gs/gs_texreplace.h"

#include <unordered_set>
#include "Kernel/Syscalls/Helpers/State.h"
#include "Kernel/Stubs/CD.h"
#include "Kernel/Stubs/MemoryCard.h"
#include "Kernel/Stubs/Pad.h"

#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
#include "imgui.h"
#include "rlImGui.h"
#include "raylib.h"
#endif

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cfloat>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <exception>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

extern std::atomic<bool> g_ps2ShowFps; // ps2_runtime.cpp
extern std::atomic<bool> g_ps2HostVsync; // ps2_runtime.cpp
extern std::atomic<bool> g_ps2MatchRefresh;
#include "ps2_osd.h"
extern std::atomic<bool> g_ps2Widescreen; // ps2_runtime.cpp
extern std::atomic<bool> g_ps2Fullscreen; // ps2_runtime.cpp: tela cheia (F11)
extern std::atomic<int> g_ps2DrawDist; // ps2_runtime.cpp: draw distance do RPG (1..10)
extern std::atomic<bool> g_ps2NoExtraHit, g_ps2NoJankenpon, g_ps2NoSupport; // ps2_runtime.cpp: cheats do UN5
extern std::atomic<int> g_ps2FpsNext;
extern std::atomic<bool> g_ps2WideNext, g_ps2Card100, g_ps2Card100Next;
const char *ps2VideoSettingsAutoSave(); // ps2_runtime.cpp: grava o .ini se algo mudou (nullptr = nada novo)

namespace
{
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
    const char *threadStatusName(EeThreadStatus status)
    {
        switch (status)
        {
        case EeThreadStatus::Running:
            return "RUN";
        case EeThreadStatus::Ready:
            return "READY";
        case EeThreadStatus::Waiting:
            return "WAIT";
        case EeThreadStatus::Suspended:
            return "SUSPEND";
        case EeThreadStatus::WaitingSuspended:
            return "WAITSUSP";
        case EeThreadStatus::Dormant:
            return "DORMANT";
        default:
            return "?";
        }
    }

    const char *waitTypeName(EeWaitReason waitType)
    {
        switch (waitType)
        {
        case EeWaitReason::None:
            return "NONE";
        case EeWaitReason::Sleep:
            return "SLEEP";
        case EeWaitReason::Semaphore:
            return "SEMA";
        case EeWaitReason::EventFlag:
            return "EVENT";
        case EeWaitReason::VSync:
            return "VSYNC";
        case EeWaitReason::External:
            return "EXTERNAL";
        case EeWaitReason::Mpeg:
            return "MPEG";
        default:
            return "?";
        }
    }

    std::string iopRpcSidName(const ps2x::iop::DebugSnapshot &snapshot, uint32_t sid)
    {
        for (const ps2x::iop::DebugService &service : snapshot.services)
        {
            if (service.active && std::find(service.sids.begin(), service.sids.end(), sid) !=
                service.sids.end())
            {
                return service.name;
            }
        }
        return {};
    }

    std::string pressedPadButtons(uint16_t activeLowButtons)
    {
        struct ButtonName
        {
            uint16_t mask;
            const char *name;
        };
        static constexpr ButtonName buttons[] = {
            {1u << 0, "Select"},
            {1u << 1, "L3"},
            {1u << 2, "R3"},
            {1u << 3, "Start"},
            {1u << 4, "Up"},
            {1u << 5, "Right"},
            {1u << 6, "Down"},
            {1u << 7, "Left"},
            {1u << 8, "L2"},
            {1u << 9, "R2"},
            {1u << 10, "L1"},
            {1u << 11, "R1"},
            {1u << 12, "Triangle"},
            {1u << 13, "Circle"},
            {1u << 14, "Cross"},
            {1u << 15, "Square"},
        };

        std::string out;
        for (const ButtonName &button : buttons)
        {
            if ((activeLowButtons & button.mask) == 0u)
            {
                if (!out.empty())
                {
                    out += ", ";
                }
                out += button.name;
            }
        }
        return out.empty() ? std::string("none") : out;
    }

    std::string rpcDebugFlags(uint32_t flags)
    {
        struct FlagName
        {
            uint32_t mask;
            const char *name;
        };
        static constexpr FlagName names[] = {
            {kSifRpcDebugFlagNowait, "nowait"},
            {kSifRpcDebugFlagHandledByHle, "hle"},
            {kSifRpcDebugFlagCallback, "callback"},
            {kSifRpcDebugFlagMissingClient, "bad-client"},
            {kSifRpcDebugFlagServerDispatch, "server"},
            {kSifRpcDebugFlagUnhandled, "unhandled"},
            {kSifRpcDebugFlagFallbackCopy, "fallback-copy"},
            {kSifRpcDebugFlagFallbackZero, "fallback-zero"},
        };

        std::string out;
        for (const FlagName &name : names)
        {
            if ((flags & name.mask) != 0u)
            {
                if (!out.empty())
                {
                    out += ",";
                }
                out += name.name;
            }
        }
        return out;
    }

    std::string rpcPreviewBytes(const uint8_t *bytes, uint32_t count)
    {
        if (!bytes || count == 0u)
        {
            return "";
        }

        std::string out;
        char item[4] = {};
        for (uint32_t i = 0; i < count; ++i)
        {
            std::snprintf(item, sizeof(item), "%02X", bytes[i]);
            if (!out.empty())
            {
                out.push_back(' ');
            }
            out += item;
        }
        return out;
    }

    template <typename T>
    bool readGuestObjectNoThrow(uint8_t *rdram, uint32_t addr, T &out)
    {
        if (!rdram || addr == 0u)
        {
            return false;
        }

        uint8_t *ptr = getMemPtr(rdram, addr);
        if (!ptr)
        {
            return false;
        }

        std::memcpy(&out, ptr, sizeof(T));
        return true;
    }

    const char *primTypeName(GSPrimType type)
    {
        switch (type)
        {
        case GS_PRIM_POINT:
            return "POINT";
        case GS_PRIM_LINE:
            return "LINE";
        case GS_PRIM_LINESTRIP:
            return "LINE_STRIP";
        case GS_PRIM_TRIANGLE:
            return "TRI";
        case GS_PRIM_TRISTRIP:
            return "TRI_STRIP";
        case GS_PRIM_TRIFAN:
            return "TRI_FAN";
        case GS_PRIM_SPRITE:
            return "SPRITE";
        default:
            return "?";
        }
    }

    const char *gsDebugEventKindName(GSDebugEventKind kind)
    {
        switch (kind)
        {
        case GSDebugEventKind::GifTag:
            return "GIF";
        case GSDebugEventKind::Register:
            return "REG";
        case GSDebugEventKind::Draw:
            return "DRAW";
        case GSDebugEventKind::Transfer:
            return "XFER";
        case GSDebugEventKind::Present:
            return "PRESENT";
        default:
            return "?";
        }
    }

    const char *gifFormatName(uint8_t flg)
    {
        switch (flg)
        {
        case GIF_FMT_PACKED:
            return "PACKED";
        case GIF_FMT_REGLIST:
            return "REGLIST";
        case GIF_FMT_IMAGE:
            return "IMAGE";
        case GIF_FMT_DISABLED:
            return "DISABLED";
        default:
            return "?";
        }
    }

    const char *gsRegName(uint8_t reg)
    {
        switch (reg)
        {
        case GS_REG_PRIM:
            return "PRIM";
        case GS_REG_RGBAQ:
            return "RGBAQ";
        case GS_REG_ST:
            return "ST";
        case GS_REG_UV:
            return "UV";
        case GS_REG_XYZF2:
            return "XYZF2";
        case GS_REG_XYZ2:
            return "XYZ2";
        case GS_REG_TEX0_1:
            return "TEX0_1";
        case GS_REG_TEX0_2:
            return "TEX0_2";
        case GS_REG_CLAMP_1:
            return "CLAMP_1";
        case GS_REG_CLAMP_2:
            return "CLAMP_2";
        case GS_REG_XYZF3:
            return "XYZF3";
        case GS_REG_XYZ3:
            return "XYZ3";
        case GS_REG_TEX1_1:
            return "TEX1_1";
        case GS_REG_TEX1_2:
            return "TEX1_2";
        case GS_REG_TEX2_1:
            return "TEX2_1";
        case GS_REG_TEX2_2:
            return "TEX2_2";
        case GS_REG_XYOFFSET_1:
            return "XYOFFSET_1";
        case GS_REG_XYOFFSET_2:
            return "XYOFFSET_2";
        case GS_REG_PRMODECONT:
            return "PRMODECONT";
        case GS_REG_PRMODE:
            return "PRMODE";
        case GS_REG_TEXCLUT:
            return "TEXCLUT";
        case GS_REG_TEXA:
            return "TEXA";
        case GS_REG_SCISSOR_1:
            return "SCISSOR_1";
        case GS_REG_SCISSOR_2:
            return "SCISSOR_2";
        case GS_REG_ALPHA_1:
            return "ALPHA_1";
        case GS_REG_ALPHA_2:
            return "ALPHA_2";
        case GS_REG_TEST_1:
            return "TEST_1";
        case GS_REG_TEST_2:
            return "TEST_2";
        case GS_REG_FBA_1:
            return "FBA_1";
        case GS_REG_FBA_2:
            return "FBA_2";
        case GS_REG_FRAME_1:
            return "FRAME_1";
        case GS_REG_FRAME_2:
            return "FRAME_2";
        case GS_REG_ZBUF_1:
            return "ZBUF_1";
        case GS_REG_ZBUF_2:
            return "ZBUF_2";
        case GS_REG_BITBLTBUF:
            return "BITBLTBUF";
        case GS_REG_TRXPOS:
            return "TRXPOS";
        case GS_REG_TRXREG:
            return "TRXREG";
        case GS_REG_TRXDIR:
            return "TRXDIR";
        case GS_REG_HWREG:
            return "HWREG";
        case GS_REG_SIGNAL:
            return "SIGNAL";
        case GS_REG_FINISH:
            return "FINISH";
        case GS_REG_LABEL:
            return "LABEL";
        default:
            return "?";
        }
    }

    void textHex32(const char *label, uint32_t value)
    {
        ImGui::Text("%s: 0x%08X", label, value);
    }

    void textHex64(const char *label, uint64_t value)
    {
        ImGui::Text("%s: 0x%016llX", label, static_cast<unsigned long long>(value));
    }

    uint32_t readGuestU32NoThrow(uint8_t *rdram, uint32_t addr)
    {
        if (!rdram || addr == 0u)
        {
            return 0u;
        }

        uint8_t *ptr = getMemPtr(rdram, addr);
        if (!ptr)
        {
            return 0u;
        }

        uint32_t value = 0u;
        std::memcpy(&value, ptr, sizeof(value));
        return value;
    }

    std::string pathToString(const std::filesystem::path &path)
    {
        if (path.empty())
        {
            return std::string("<empty>");
        }
        return path.string();
    }

    void textPath(const char *label, const std::filesystem::path &path)
    {
        const std::string value = pathToString(path);
        ImGui::Text("%s: %s", label, value.c_str());
    }

    std::filesystem::path makeDebugDumpPath(const char *name, uint32_t frameIndex)
    {
        static uint32_t s_dumpCounter = 0u;
        std::filesystem::path dir = std::filesystem::current_path() / "ps2_debug_dumps";
        std::filesystem::create_directories(dir);

        char fileName[128]{};
        std::snprintf(fileName,
                      sizeof(fileName),
                      "%s_frame_%08X_%04u.txt",
                      name,
                      frameIndex,
                      ++s_dumpCounter);
        return dir / fileName;
    }

    void dumpGsContext(std::ostream &out, const char *label, const GSContext &ctx)
    {
        out << label << "\n";
        out << "  FRAME  fbp=" << ctx.frame.fbp
            << " fbw=" << static_cast<unsigned int>(ctx.frame.fbw)
            << " psm=0x" << std::hex << static_cast<unsigned int>(ctx.frame.psm)
            << " fbmsk=0x" << ctx.frame.fbmsk << std::dec << "\n";
        out << "  ZBUF   zbp=" << ctx.zbuf.zbp
            << " psm=0x" << std::hex << static_cast<unsigned int>(ctx.zbuf.psm) << std::dec
            << " zmask=" << (ctx.zbuf.zmask ? 1u : 0u) << "\n";
        out << "  SCISSOR x=" << ctx.scissor.x0 << ".." << ctx.scissor.x1
            << " y=" << ctx.scissor.y0 << ".." << ctx.scissor.y1 << "\n";
        out << "  TEX0   tbp0=" << ctx.tex0.tbp0
            << " tbw=" << static_cast<unsigned int>(ctx.tex0.tbw)
            << " psm=0x" << std::hex << static_cast<unsigned int>(ctx.tex0.psm) << std::dec
            << " size=" << (1u << ctx.tex0.tw) << "x" << (1u << ctx.tex0.th)
            << " tcc=" << static_cast<unsigned int>(ctx.tex0.tcc)
            << " tfx=" << static_cast<unsigned int>(ctx.tex0.tfx)
            << " cbp=" << ctx.tex0.cbp
            << " cpsm=0x" << std::hex << static_cast<unsigned int>(ctx.tex0.cpsm) << std::dec
            << " csm=" << static_cast<unsigned int>(ctx.tex0.csm)
            << " csa=" << static_cast<unsigned int>(ctx.tex0.csa)
            << " cld=" << static_cast<unsigned int>(ctx.tex0.cld) << "\n";
        out << "  XYOFFSET ofx=" << ctx.xyoffset.ofx << " ofy=" << ctx.xyoffset.ofy << "\n";
        out << "  TEST   0x" << std::hex << std::setw(16) << std::setfill('0') << ctx.test << std::setfill(' ') << std::dec
            << " ATE=" << ((ctx.test >> 0) & 1ull)
            << " ATST=" << ((ctx.test >> 1) & 7ull)
            << " AREF=0x" << std::hex << ((ctx.test >> 4) & 0xffull) << std::dec
            << " AFAIL=" << ((ctx.test >> 12) & 3ull)
            << " DATE=" << ((ctx.test >> 14) & 1ull)
            << " DATM=" << ((ctx.test >> 15) & 1ull)
            << " ZTE=" << ((ctx.test >> 16) & 1ull)
            << " ZTST=" << ((ctx.test >> 17) & 3ull) << "\n";
        out << "  ALPHA  0x" << std::hex << std::setw(16) << std::setfill('0') << ctx.alpha << std::setfill(' ') << std::dec << "\n";
        out << "  TEX1   0x" << std::hex << std::setw(16) << std::setfill('0') << ctx.tex1 << std::setfill(' ') << std::dec << "\n";
        out << "  CLAMP  0x" << std::hex << std::setw(16) << std::setfill('0') << ctx.clamp << std::setfill(' ') << std::dec << "\n";
        out << "  FBA    0x" << std::hex << std::setw(16) << std::setfill('0') << ctx.fba << std::setfill(' ') << std::dec << "\n";
    }

    bool writeGsDebugDump(const std::filesystem::path &path,
                          const GSRegisters &regs,
                          const GSDebugSnapshot &gs,
                          const std::vector<GSDebugHistoryEntry> &history,
                          bool currentFrameOnly,
                          bool drawsOnly,
                          uint32_t latestFrame,
                          std::string &error)
    {
        try
        {
            std::filesystem::create_directories(path.parent_path());
            std::ofstream out(path, std::ios::out | std::ios::trunc);
            if (!out)
            {
                error = "failed to open output file";
                return false;
            }

            out << "PS2 Runtime GS debug dump\n";
            out << "path: " << path.string() << "\n";
            out << "latestFrame: " << latestFrame << "\n";
            out << "filters: currentFrameOnly=" << (currentFrameOnly ? 1u : 0u)
                << " drawsOnly=" << (drawsOnly ? 1u : 0u) << "\n\n";

            out << "[GS private registers]\n";
            out << std::hex << std::setfill('0');
            out << "PMODE    0x" << std::setw(16) << regs.pmode << "\n";
            out << "SMODE2   0x" << std::setw(16) << regs.smode2 << "\n";
            out << "DISPFB1  0x" << std::setw(16) << regs.dispfb1 << "\n";
            out << "DISPLAY1 0x" << std::setw(16) << regs.display1 << "\n";
            out << "DISPFB2  0x" << std::setw(16) << regs.dispfb2 << "\n";
            out << "DISPLAY2 0x" << std::setw(16) << regs.display2 << "\n";
            out << "BGCOLOR  0x" << std::setw(16) << regs.bgcolor << "\n";
            out << "CSR      0x" << std::setw(16) << regs.csr.load() << "\n";
            out << "IMR      0x" << std::setw(16) << regs.imr << "\n";
            out << "BUSDIR   0x" << std::setw(16) << regs.busdir << "\n";
            out << "SIGLBLID 0x" << std::setw(16) << regs.siglblid << "\n\n";
            out << std::dec << std::setfill(' ');

            out << "[GS draw state]\n";
            out << "PRIM type=" << primTypeName(gs.prim.type)
                << " iip=" << gs.prim.iip
                << " tme=" << gs.prim.tme
                << " fge=" << gs.prim.fge
                << " abe=" << gs.prim.abe
                << " aa1=" << gs.prim.aa1
                << " fst=" << gs.prim.fst
                << " ctxt=" << gs.prim.ctxt
                << " fix=" << gs.prim.fix << "\n";
            out << "TEXA ta0=0x" << std::hex << static_cast<unsigned int>(gs.texa.ta0) << std::dec
                << " aem=" << (gs.texa.aem ? 1u : 0u)
                << " ta1=0x" << std::hex << static_cast<unsigned int>(gs.texa.ta1) << std::dec
                << " TEXCLUT cbw=" << gs.texclut.cbw
                << " cou=" << gs.texclut.cou
                << " cov=" << gs.texclut.cov << "\n";
            out << "BITBLT sbp=" << gs.bitbltbuf.sbp
                << " sbw=" << gs.bitbltbuf.sbw
                << " spsm=0x" << std::hex << static_cast<unsigned int>(gs.bitbltbuf.spsm) << std::dec
                << " dbp=" << gs.bitbltbuf.dbp
                << " dbw=" << gs.bitbltbuf.dbw
                << " dpsm=0x" << std::hex << static_cast<unsigned int>(gs.bitbltbuf.dpsm) << std::dec << "\n";
            out << "TRXPOS ss=(" << gs.trxpos.ssax << "," << gs.trxpos.ssay << ")"
                << " ds=(" << gs.trxpos.dsax << "," << gs.trxpos.dsay << ")"
                << " dir=" << gs.trxpos.dir
                << " TRXREG=" << gs.trxreg.rrw << "x" << gs.trxreg.rrh
                << " TRXDIR=" << gs.trxdir
                << " copied=" << gs.transferCopiedPixels << "/" << gs.transferTotalPixels
                << " at=(" << gs.transferX << "," << gs.transferY << ")\n";
            out << "Host presentation has=" << (gs.hasHostPresentationFrame ? 1u : 0u)
                << " size=" << gs.hostPresentationWidth << "x" << gs.hostPresentationHeight
                << " displayFbp=" << gs.hostPresentationDisplayFbp
                << " sourceFbp=" << gs.hostPresentationSourceFbp
                << " preferred=" << (gs.hostPresentationUsedPreferred ? 1u : 0u)
                << " lastDisplayBaseBytes=0x" << std::hex << gs.lastDisplayBaseBytes << std::dec
                << " localToHostPending=" << gs.localToHostPendingBytes << "\n";
            out << "Preferred source has=" << (gs.hasPreferredDisplaySource ? 1u : 0u)
                << " frame fbp=" << gs.preferredDisplaySourceFrame.fbp
                << " fbw=" << gs.preferredDisplaySourceFrame.fbw
                << " psm=0x" << std::hex << static_cast<unsigned int>(gs.preferredDisplaySourceFrame.psm) << std::dec
                << " destFbp=" << gs.preferredDisplayDestFbp << "\n\n";

            out << "[GS context state]\n";
            dumpGsContext(out, "Context 0", gs.ctx[0]);
            dumpGsContext(out, "Context 1", gs.ctx[1]);
            out << "\n";

            out << "[GS history]\n";
            out << "seq\tframe\ttick\tkind\tprim\tctx\tframe\tzbuf\ttest\talpha\ttex0\txy\tz\ta\tdetail\tpresent\n";
            for (auto it = history.rbegin(); it != history.rend(); ++it)
            {
                const GSDebugHistoryEntry &row = *it;
                if (currentFrameOnly && row.frameIndex != latestFrame)
                {
                    continue;
                }
                if (drawsOnly && row.kind != GSDebugEventKind::Draw)
                {
                    continue;
                }

                out << row.seq << '\t'
                    << row.frameIndex << '\t'
                    << row.vsyncTick << '\t'
                    << gsDebugEventKindName(row.kind) << '\t'
                    << primTypeName(row.prim.type) << '\t'
                    << (row.prim.ctxt ? 1u : 0u) << '\t'
                    << "fbp=" << row.frame.fbp << "/fbw=" << static_cast<unsigned int>(row.frame.fbw) << "/psm=0x" << std::hex << static_cast<unsigned int>(row.frame.psm) << std::dec << '\t'
                    << "zbp=" << row.zbuf.zbp << "/psm=0x" << std::hex << static_cast<unsigned int>(row.zbuf.psm) << std::dec << "/m=" << (row.zbuf.zmask ? 1u : 0u) << '\t'
                    << "0x" << std::hex << row.test << std::dec << '\t'
                    << "0x" << std::hex << row.alpha << std::dec << '\t'
                    << "tbp=" << row.tex0.tbp0 << "/psm=0x" << std::hex << static_cast<unsigned int>(row.tex0.psm) << std::dec << "/size=" << (1u << row.tex0.tw) << "x" << (1u << row.tex0.th) << "/cbp=" << row.tex0.cbp << '\t';

                if (row.kind == GSDebugEventKind::Draw)
                {
                    out << row.xMin << ".." << row.xMax << "/" << row.yMin << ".." << row.yMax << '\t'
                        << row.zMin << ".." << row.zMax << '\t'
                        << static_cast<unsigned int>(row.aMin) << ".." << static_cast<unsigned int>(row.aMax) << '\t';
                }
                else
                {
                    out << "-\t-\t-\t";
                }

                if (row.kind == GSDebugEventKind::GifTag)
                {
                    out << gifFormatName(row.gifFlg) << " nloop=" << row.gifNloop << " nreg=" << row.gifNreg << " size=" << row.gifSizeBytes;
                }
                else if (row.kind == GSDebugEventKind::Register)
                {
                    out << gsRegName(row.reg) << "(0x" << std::hex << static_cast<unsigned int>(row.reg) << ")=0x" << row.regValue << std::dec;
                }
                else if (row.kind == GSDebugEventKind::Transfer)
                {
                    out << "TRXDIR=" << row.trxdir << " " << row.trxreg.rrw << "x" << row.trxreg.rrh
                        << " pix=" << row.transferPixels << " sbp=" << row.bitbltbuf.sbp << " dbp=" << row.bitbltbuf.dbp;
                }
                else
                {
                    out << "-";
                }
                out << '\t';
                if (row.kind == GSDebugEventKind::Present)
                {
                    out << row.width << "x" << row.height
                        << " display=" << row.displayFbp
                        << " source=" << row.sourceFbp
                        << " pref=" << (row.usedPreferred ? 1u : 0u);
                }
                else
                {
                    out << "-";
                }
                out << '\n';
            }

            return true;
        }
        catch (const std::exception &ex)
        {
            error = ex.what();
            return false;
        }
    }

    void drawGsContext(const char *label, const GSContext &ctx)
    {
        if (!ImGui::TreeNode(label))
        {
            return;
        }

        ImGui::Text("FRAME fbp=%u fbw=%u psm=0x%02X fbmsk=0x%08X",
                    ctx.frame.fbp,
                    ctx.frame.fbw,
                    static_cast<unsigned int>(ctx.frame.psm),
                    ctx.frame.fbmsk);
        ImGui::Text("ZBUF  zbp=%u psm=0x%02X zmask=%u",
                    ctx.zbuf.zbp,
                    static_cast<unsigned int>(ctx.zbuf.psm),
                    ctx.zbuf.zmask ? 1u : 0u);
        ImGui::Text("SCISSOR x=%u..%u y=%u..%u",
                    ctx.scissor.x0,
                    ctx.scissor.x1,
                    ctx.scissor.y0,
                    ctx.scissor.y1);
        ImGui::Text("TEX0 tbp0=%u tbw=%u psm=0x%02X tw=%u th=%u tcc=%u tfx=%u cbp=%u cpsm=0x%02X csm=%u csa=%u cld=%u",
                    ctx.tex0.tbp0,
                    static_cast<unsigned int>(ctx.tex0.tbw),
                    static_cast<unsigned int>(ctx.tex0.psm),
                    static_cast<unsigned int>(ctx.tex0.tw),
                    static_cast<unsigned int>(ctx.tex0.th),
                    static_cast<unsigned int>(ctx.tex0.tcc),
                    static_cast<unsigned int>(ctx.tex0.tfx),
                    ctx.tex0.cbp,
                    static_cast<unsigned int>(ctx.tex0.cpsm),
                    static_cast<unsigned int>(ctx.tex0.csm),
                    static_cast<unsigned int>(ctx.tex0.csa),
                    static_cast<unsigned int>(ctx.tex0.cld));
        ImGui::Text("XYOFFSET ofx=%u ofy=%u", ctx.xyoffset.ofx, ctx.xyoffset.ofy);
        textHex64("TEST", ctx.test);
        ImGui::SameLine();
        ImGui::Text("ATE=%llu ATST=%llu AREF=0x%02llX AFAIL=%llu DATE=%llu DATM=%llu ZTE=%llu ZTST=%llu",
                    (ctx.test >> 0) & 1ull,
                    (ctx.test >> 1) & 7ull,
                    (ctx.test >> 4) & 0xffull,
                    (ctx.test >> 12) & 3ull,
                    (ctx.test >> 14) & 1ull,
                    (ctx.test >> 15) & 1ull,
                    (ctx.test >> 16) & 1ull,
                    (ctx.test >> 17) & 3ull);
        textHex64("ALPHA", ctx.alpha);
        textHex64("TEX1", ctx.tex1);
        textHex64("CLAMP", ctx.clamp);
        textHex64("FBA", ctx.fba);
        ImGui::TreePop();
    }

    void drawHexDump(uint8_t *rdram, uint32_t startAddr, uint32_t bytes)
    {
        bytes = std::clamp<uint32_t>(bytes, 16u, 0x1000u);
        const uint32_t alignedStart = startAddr & ~0x0fu;
        for (uint32_t off = 0u; off < bytes; off += 16u)
        {
            const uint32_t addr = alignedStart + off;
            uint8_t *ptr = getMemPtr(rdram, addr);
            if (!ptr)
            {
                ImGui::Text("%08X: <invalid>", addr);
                continue;
            }

            char hex[16 * 3 + 1]{};
            char ascii[17]{};
            for (uint32_t i = 0u; i < 16u; ++i)
            {
                const uint8_t b = ptr[i];
                std::snprintf(hex + i * 3, sizeof(hex) - i * 3, "%02X ", b);
                ascii[i] = (b >= 32u && b < 127u) ? static_cast<char>(b) : '.';
            }
            ImGui::Text("%08X: %s |%s|", addr, hex, ascii);
        }
    }

    void drawCpuTab(PS2Runtime &runtime, bool showRegisters)
    {
        const bool executingGuest = runtime.eeScheduler().isExecutingGuest();
        const EeKernelSnapshot schedulerSnapshot = runtime.eeScheduler().snapshot();
        const EeThreadSnapshot *selectedThread = nullptr;
        if (!executingGuest)
        {
            const auto running = std::find_if(schedulerSnapshot.threads.begin(),
                                              schedulerSnapshot.threads.end(),
                                              [&](const EeThreadSnapshot &thread)
                                              { return thread.id == schedulerSnapshot.runningThreadId; });
            if (running != schedulerSnapshot.threads.end())
            {
                selectedThread = &*running;
            }
            else
            {
                const auto blocked = std::find_if(schedulerSnapshot.threads.begin(),
                                                  schedulerSnapshot.threads.end(),
                                                  [](const EeThreadSnapshot &thread)
                                                  { return thread.status != EeThreadStatus::Dormant; });
                if (blocked != schedulerSnapshot.threads.end())
                {
                    selectedThread = &*blocked;
                }
                else if (!schedulerSnapshot.threads.empty())
                {
                    selectedThread = &schedulerSnapshot.threads.front();
                }
            }
        }

        const uint32_t pc = selectedThread ? selectedThread->pc : runtime.m_debugPc.load(std::memory_order_relaxed);
        const uint32_t ra = selectedThread ? selectedThread->ra : runtime.m_debugRa.load(std::memory_order_relaxed);
        const uint32_t sp = selectedThread ? selectedThread->sp : runtime.m_debugSp.load(std::memory_order_relaxed);
        const uint32_t gp = selectedThread ? selectedThread->contextGp : runtime.m_debugGp.load(std::memory_order_relaxed);

        ImGui::Text("Runtime: %s", runtime.isStopRequested() ? "stop requested" : "running");
        ImGui::Text("EE executor: %s", executingGuest ? "guest" : "scheduler");
        if (selectedThread)
        {
            ImGui::SameLine();
            ImGui::TextDisabled("(thread %d: %s/%s)", selectedThread->id, threadStatusName(selectedThread->status), waitTypeName(selectedThread->waitReason));
        }
        ImGui::Separator();
        textHex32("PC", pc);
        ImGui::SameLine();
        textHex32("RA", ra);
        textHex32("SP", sp);
        ImGui::SameLine();
        textHex32("GP", gp);

        if (ImGui::Button(ps2Tr("Copy PC/RA/SP/GP", "Copiar PC/RA/SP/GP")))
        {
            char buf[256]{};
            std::snprintf(buf, sizeof(buf), "pc=0x%08X ra=0x%08X sp=0x%08X gp=0x%08X", pc, ra, sp, gp);
            ImGui::SetClipboardText(buf);
        }

        ImGui::TextDisabled(ps2Tr("full context snapshot is best-effort while guest is running", "com o jogo rodando, os registradores são aproximados"));

        if (showRegisters)
        {
            const R5900Context &cpu = runtime.cpu();
            if (ImGui::BeginTable("gpr", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable))
            {
                ImGui::TableSetupColumn("Reg");
                ImGui::TableSetupColumn("Lo32");
                ImGui::TableSetupColumn("Hi32[1]");
                ImGui::TableSetupColumn("Hi64[2:3]");
                ImGui::TableHeadersRow();
                for (int i = 0; i < 32; ++i)
                {
                    const uint32_t w0 = static_cast<uint32_t>(_mm_extract_epi32(cpu.r[i], 0));
                    const uint32_t w1 = static_cast<uint32_t>(_mm_extract_epi32(cpu.r[i], 1));
                    const uint32_t w2 = static_cast<uint32_t>(_mm_extract_epi32(cpu.r[i], 2));
                    const uint32_t w3 = static_cast<uint32_t>(_mm_extract_epi32(cpu.r[i], 3));
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::Text("r%d", i);
                    ImGui::TableNextColumn();
                    ImGui::Text("0x%08X", w0);
                    ImGui::TableNextColumn();
                    ImGui::Text("0x%08X", w1);
                    ImGui::TableNextColumn();
                    ImGui::Text("0x%08X_%08X", w3, w2);
                }
                ImGui::EndTable();
            }

            ImGui::SeparatorText("COP0");
            ImGui::Text("Status=0x%08X Cause=0x%08X EPC=0x%08X Count=0x%08X Compare=0x%08X BadVAddr=0x%08X",
                        cpu.cop0_status,
                        cpu.cop0_cause,
                        cpu.cop0_epc,
                        cpu.cop0_count,
                        cpu.cop0_compare,
                        cpu.cop0_badvaddr);
        }
    }

    void drawThreadsTab(PS2Runtime &runtime)
    {
        const EeKernelSnapshot snapshot = runtime.eeScheduler().snapshot();
        ImGui::Text(ps2Tr("Threads: %zu running=%d", "Threads: %zu rodando=%d"), snapshot.threads.size(), snapshot.runningThreadId);
        ImGui::Text("EE cycle: %llu  slice end: %llu  next event: %llu",
                    static_cast<unsigned long long>(snapshot.eeCycle),
                    static_cast<unsigned long long>(snapshot.sliceEndCycle),
                    static_cast<unsigned long long>(snapshot.nextEventCycle));
        if (ImGui::BeginTable("threads", 15, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY, ImVec2(0, 320)))
        {
            ImGui::TableSetupColumn("ID");
            ImGui::TableSetupColumn(ps2Tr("Status", "Estado"));
            ImGui::TableSetupColumn(ps2Tr("Wait", "Espera"));
            ImGui::TableSetupColumn("WaitId");
            ImGui::TableSetupColumn("PC");
            ImGui::TableSetupColumn("RA");
            ImGui::TableSetupColumn("SP");
            ImGui::TableSetupColumn("Ctx GP");
            ImGui::TableSetupColumn("Entry");
            ImGui::TableSetupColumn("Stack");
            ImGui::TableSetupColumn("GP");
            ImGui::TableSetupColumn("Prio");
            ImGui::TableSetupColumn(ps2Tr("Wake", "Acordar"));
            ImGui::TableSetupColumn("Susp");
            ImGui::TableSetupColumn("Inv");
            ImGui::TableHeadersRow();
            for (const EeThreadSnapshot &row : snapshot.threads)
            {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("%d", row.id);
                ImGui::TableNextColumn();
                ImGui::Text("%s", threadStatusName(row.status));
                ImGui::TableNextColumn();
                ImGui::Text("%s", waitTypeName(row.waitReason));
                ImGui::TableNextColumn();
                ImGui::Text("%d", row.waitId);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.pc);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.ra);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.sp);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.contextGp);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.entry);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X/%u", row.stack, row.stackSize);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.gp);
                ImGui::TableNextColumn();
                ImGui::Text("%d/%d", row.currentPriority, row.initialPriority);
                ImGui::TableNextColumn();
                ImGui::Text("%u", row.wakeupCount);
                ImGui::TableNextColumn();
                ImGui::Text("%d", row.suspendCount);
                ImGui::TableNextColumn();
                ImGui::Text("%u", row.invocationDepth);
            }
            ImGui::EndTable();
        }
    }

    void drawKernelTab(PS2Runtime &runtime)
    {
        const EeKernelSnapshot snapshot = runtime.eeScheduler().snapshot();
        ImGui::SeparatorText(ps2Tr("Semaphores", "Semáforos"));
        {
            if (ImGui::BeginTable("semas", 7, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable))
            {
                ImGui::TableSetupColumn("ID");
                ImGui::TableSetupColumn(ps2Tr("Count", "Contagem"));
                ImGui::TableSetupColumn("Max");
                ImGui::TableSetupColumn("Init");
                ImGui::TableSetupColumn(ps2Tr("Waiters", "Esperando"));
                ImGui::TableSetupColumn("Attr");
                ImGui::TableSetupColumn(ps2Tr("Deleted", "Apagado"));
                ImGui::TableHeadersRow();
                for (const EeSemaphoreSnapshot &sema : snapshot.semaphores)
                {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::Text("%d", sema.id);
                    ImGui::TableNextColumn();
                    ImGui::Text("%d", sema.count);
                    ImGui::TableNextColumn();
                    ImGui::Text("%d", sema.maxCount);
                    ImGui::TableNextColumn();
                    ImGui::Text("-");
                    ImGui::TableNextColumn();
                    ImGui::Text("%u", sema.waiters);
                    ImGui::TableNextColumn();
                    ImGui::Text("-");
                    ImGui::TableNextColumn();
                    ImGui::Text("0");
                }
                ImGui::EndTable();
            }
        }

        ImGui::SeparatorText(ps2Tr("Event flags", "Flags de evento"));
        {
            if (ImGui::BeginTable("evf", 6, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable))
            {
                ImGui::TableSetupColumn("ID");
                ImGui::TableSetupColumn("Bits");
                ImGui::TableSetupColumn("Init");
                ImGui::TableSetupColumn(ps2Tr("Waiters", "Esperando"));
                ImGui::TableSetupColumn("Attr");
                ImGui::TableSetupColumn(ps2Tr("Deleted", "Apagado"));
                ImGui::TableHeadersRow();
                for (const EeEventFlagSnapshot &evf : snapshot.eventFlags)
                {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::Text("%d", evf.id);
                    ImGui::TableNextColumn();
                    ImGui::Text("0x%08X", evf.bits);
                    ImGui::TableNextColumn();
                    ImGui::Text("0x%08X", evf.initBits);
                    ImGui::TableNextColumn();
                    ImGui::Text("%u", evf.waiters);
                    ImGui::TableNextColumn();
                    ImGui::Text("0x%08X", evf.attr);
                    ImGui::TableNextColumn();
                    ImGui::Text("0");
                }
                ImGui::EndTable();
            }
        }
    }

    void drawIopTab(PS2Runtime &runtime)
    {
        uint8_t *rdram = runtime.memory().getRDRAM();
        const ps2x::iop::DebugSnapshot iopSnapshot = runtime.iopDebugSnapshot();

        struct ModuleRow
        {
            int32_t id = 0;
            std::string path;
            std::string pathKey;
            uint32_t refCount = 0;
            bool loaded = false;
        };

        std::vector<ModuleRow> modules;
        uint32_t moduleLogCount = 0;
        int32_t nextModuleId = 0;
        {
            std::lock_guard<std::mutex> lock(g_sif_module_mutex);
            modules.reserve(g_sif_modules_by_id.size());
            for (const auto &[id, record] : g_sif_modules_by_id)
            {
                ModuleRow row{};
                row.id = id;
                row.path = record.path;
                row.pathKey = record.pathKey;
                row.refCount = record.refCount;
                row.loaded = record.loaded;
                modules.push_back(std::move(row));
            }
            moduleLogCount = g_sif_module_log_count;
            nextModuleId = g_next_sif_module_id;
        }
        std::sort(modules.begin(), modules.end(), [](const ModuleRow &a, const ModuleRow &b)
                  { return a.id < b.id; });

        struct RpcServerRow
        {
            uint32_t sid = 0;
            uint32_t sdPtr = 0;
            bool readable = false;
            t_SifRpcServerData sd{};
        };

        struct RpcClientRow
        {
            uint32_t clientPtr = 0;
            bool busy = false;
            uint32_t lastRpc = 0;
            uint32_t sid = 0;
            bool readable = false;
            t_SifRpcClientData cd{};
        };

        std::vector<RpcServerRow> servers;
        std::vector<RpcClientRow> clients;
        bool rpcInitialized = false;
        uint32_t rpcNextId = 0;
        uint32_t rpcPacketIndex = 0;
        uint32_t rpcServerIndex = 0;
        uint32_t rpcActiveQueue = 0;
        {
            std::lock_guard<std::mutex> lock(g_rpc_mutex);
            rpcInitialized = g_rpc_initialized;
            rpcNextId = g_rpc_next_id;
            rpcPacketIndex = g_rpc_packet_index;
            rpcServerIndex = g_rpc_server_index;
            rpcActiveQueue = g_rpc_active_queue;
            servers.reserve(g_rpc_servers.size());
            for (const auto &[sid, state] : g_rpc_servers)
            {
                RpcServerRow row{};
                row.sid = sid;
                row.sdPtr = state.sd_ptr;
                row.readable = readGuestObjectNoThrow(rdram, state.sd_ptr, row.sd);
                servers.push_back(row);
            }

            clients.reserve(g_rpc_clients.size());
            for (const auto &[clientPtr, state] : g_rpc_clients)
            {
                RpcClientRow row{};
                row.clientPtr = clientPtr;
                row.busy = state.busy;
                row.lastRpc = state.last_rpc;
                row.sid = state.sid;
                row.readable = readGuestObjectNoThrow(rdram, clientPtr, row.cd);
                clients.push_back(row);
            }
        }
        std::sort(servers.begin(), servers.end(), [](const RpcServerRow &a, const RpcServerRow &b)
                  { return a.sid < b.sid; });
        std::sort(clients.begin(), clients.end(), [](const RpcClientRow &a, const RpcClientRow &b)
                  { return a.clientPtr < b.clientPtr; });

        auto hasServer = [&](uint32_t sid)
        {
            return std::any_of(servers.begin(), servers.end(), [sid](const RpcServerRow &row)
                               { return row.sid == sid; });
        };

        ImGui::SeparatorText(ps2Tr("IOP / SIF modules", "Módulos do IOP / SIF"));
        ImGui::Text("Tracked modules: %zu loaded=%zu nextId=%d moduleLogs=%u",
                    modules.size(),
                    static_cast<size_t>(std::count_if(modules.begin(), modules.end(), [](const ModuleRow &row)
                                                      { return row.loaded; })),
                    nextModuleId,
                    moduleLogCount);
        ImGui::TextDisabled(ps2Tr("This table is fed by SifLoadModule/SifLoadModuleBuffer/SifStopModule tracking.", "Esta tabela vem de SifLoadModule/SifLoadModuleBuffer/SifStopModule."));

        if (ImGui::BeginTable("iop_modules", 5, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY, ImVec2(0, 180)))
        {
            ImGui::TableSetupColumn("ID");
            ImGui::TableSetupColumn(ps2Tr("Loaded", "Carregado"));
            ImGui::TableSetupColumn("Refs");
            ImGui::TableSetupColumn(ps2Tr("Key", "Chave"));
            ImGui::TableSetupColumn(ps2Tr("Path", "Caminho"));
            ImGui::TableHeadersRow();
            for (const ModuleRow &row : modules)
            {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("%d", row.id);
                ImGui::TableNextColumn();
                ImGui::Text("%s", row.loaded ? "yes" : "no");
                ImGui::TableNextColumn();
                ImGui::Text("%u", row.refCount);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(row.pathKey.c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(row.path.c_str());
            }
            ImGui::EndTable();
        }

        ImGui::SeparatorText(ps2Tr("ps2xIOP HLE services", "Serviços HLE do ps2xIOP"));
        if (ImGui::BeginTable("iop_hle_services", 5, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable))
        {
            ImGui::TableSetupColumn(ps2Tr("Service", "Serviço"));
            ImGui::TableSetupColumn(ps2Tr("Active", "Ativo"));
            ImGui::TableSetupColumn("SID");
            ImGui::TableSetupColumn(ps2Tr("EE server", "Servidor do EE"));
            ImGui::TableSetupColumn(ps2Tr("Metrics", "Medidas"));
            ImGui::TableHeadersRow();
            for (const ps2x::iop::DebugService &service : iopSnapshot.services)
            {
                if (service.sids.empty())
                {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(service.name.c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(service.active ? "yes" : "no");
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted("-");
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted("-");
                    ImGui::TableNextColumn();
                    ImGui::Text("%zu", service.metrics.size());
                    continue;
                }

                for (const uint32_t sid : service.sids)
                {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(service.name.c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(service.active ? "yes" : "no");
                    ImGui::TableNextColumn();
                    ImGui::Text("0x%08X", sid);
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(hasServer(sid) ? "yes" : "no");
                    ImGui::TableNextColumn();
                    if (service.metrics.empty())
                    {
                        ImGui::TextUnformatted("-");
                    }
                    else
                    {
                        std::string metrics;
                        for (const ps2x::iop::DebugMetric &metric : service.metrics)
                        {
                            if (!metrics.empty())
                            {
                                metrics += ", ";
                            }
                            std::ostringstream value;
                            value << metric.name << "=";
                            if (metric.hexadecimal)
                            {
                                value << "0x" << std::hex << metric.value;
                            }
                            else
                            {
                                value << std::dec << metric.value;
                            }
                            metrics += value.str();
                        }
                        ImGui::TextUnformatted(metrics.c_str());
                    }
                }
            }
            ImGui::EndTable();
        }

        for (const std::string &diagnostic : iopSnapshot.diagnostics)
        {
            ImGui::TextDisabled("%s", diagnostic.c_str());
        }

        ImGui::SeparatorText(ps2Tr("SIF RPC state", "Estado do SIF RPC"));
        ImGui::Text("initialized=%u servers=%zu clients=%zu nextId=%u packetIndex=%u serverIndex=%u activeQueue=0x%08X",
                    rpcInitialized ? 1u : 0u,
                    servers.size(),
                    clients.size(),
                    rpcNextId,
                    rpcPacketIndex,
                    rpcServerIndex,
                    rpcActiveQueue);

        if (ImGui::BeginTable("rpc_servers", 10, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY, ImVec2(0, 180)))
        {
            ImGui::TableSetupColumn("SID");
            ImGui::TableSetupColumn(ps2Tr("Name", "Nome"));
            ImGui::TableSetupColumn("sd*");
            ImGui::TableSetupColumn("func");
            ImGui::TableSetupColumn("buf");
            ImGui::TableSetupColumn("size");
            ImGui::TableSetupColumn("cfunc");
            ImGui::TableSetupColumn("queue");
            ImGui::TableSetupColumn("recv");
            ImGui::TableSetupColumn("rpc#");
            ImGui::TableHeadersRow();
            for (const RpcServerRow &row : servers)
            {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.sid);
                ImGui::TableNextColumn();
                const std::string serviceName = iopRpcSidName(iopSnapshot, row.sid);
                ImGui::TextUnformatted(serviceName.c_str());
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.sdPtr);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.readable ? row.sd.func : 0u);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.readable ? row.sd.buf : 0u);
                ImGui::TableNextColumn();
                ImGui::Text("%d", row.readable ? row.sd.size : 0);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.readable ? row.sd.cfunc : 0u);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.readable ? row.sd.base : 0u);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X/%d", row.readable ? row.sd.recvbuf : 0u, row.readable ? row.sd.rsize : 0);
                ImGui::TableNextColumn();
                ImGui::Text("%d", row.readable ? row.sd.rpc_number : 0);
            }
            ImGui::EndTable();
        }

        if (ImGui::BeginTable("rpc_clients", 9, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY, ImVec2(0, 160)))
        {
            ImGui::TableSetupColumn("client*");
            ImGui::TableSetupColumn("SID");
            ImGui::TableSetupColumn(ps2Tr("Name", "Nome"));
            ImGui::TableSetupColumn(ps2Tr("Busy", "Ocupado"));
            ImGui::TableSetupColumn("LastRpc");
            ImGui::TableSetupColumn("cmd");
            ImGui::TableSetupColumn("buf");
            ImGui::TableSetupColumn("cbuf");
            ImGui::TableSetupColumn("server*");
            ImGui::TableHeadersRow();
            for (const RpcClientRow &row : clients)
            {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.clientPtr);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.sid);
                ImGui::TableNextColumn();
                const std::string serviceName = iopRpcSidName(iopSnapshot, row.sid);
                ImGui::TextUnformatted(serviceName.c_str());
                ImGui::TableNextColumn();
                ImGui::Text("%u", row.busy ? 1u : 0u);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.lastRpc);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.readable ? row.cd.command : 0u);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.readable ? row.cd.buf : 0u);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.readable ? row.cd.cbuf : 0u);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.readable ? row.cd.server : 0u);
            }
            ImGui::EndTable();
        }
    }

    void drawRpcHistoryTab(PS2Runtime &runtime)
    {
        const ps2x::iop::DebugSnapshot iopSnapshot = runtime.iopDebugSnapshot();
        std::vector<SifRpcDebugEvent> events;
        uint64_t nextSeq = 0;
        {
            std::lock_guard<std::mutex> lock(g_rpc_mutex);
            nextSeq = g_sif_rpc_debug_next_seq;
            events.reserve(kSifRpcDebugHistoryCount);
            for (size_t i = 0; i < kSifRpcDebugHistoryCount; ++i)
            {
                const SifRpcDebugEvent &event = g_sif_rpc_debug_history[i];
                if (event.seq != 0u)
                {
                    events.push_back(event);
                }
            }
        }
        std::sort(events.begin(), events.end(), [](const SifRpcDebugEvent &a, const SifRpcDebugEvent &b)
                  { return a.seq > b.seq; });

        ImGui::Text(ps2Tr("RPC events: %zu captured, nextSeq=%llu", "Eventos RPC: %zu guardados, nextSeq=%llu"), events.size(), static_cast<unsigned long long>(nextSeq));
        ImGui::TextDisabled(ps2Tr("Ring buffer fed by SifInitRpc/SifBindRpc/SifRegisterRpc/SifCallRpc.", "Histórico de SifInitRpc/SifBindRpc/SifRegisterRpc/SifCallRpc."));

        static bool onlyCalls = false;
        static bool hideBindNoise = false;
        ImGui::Checkbox(ps2Tr("Only CallRpc", "Só CallRpc"), &onlyCalls);
        ImGui::SameLine();
        ImGui::Checkbox(ps2Tr("Hide bind/register/init", "Esconder bind/register/init"), &hideBindNoise);

        ImGui::SeparatorText(ps2Tr("IOP/RPC tracer", "Rastro do IOP/RPC"));
        ImGui::TextDisabled(ps2Tr("Unhandled rows are RPC calls that no HLE service or EE server callback consumed; the runtime used copy/zero fallback.", "As linhas não tratadas são chamadas que nenhum serviço HLE nem servidor do EE atendeu; o programa copiou ou zerou a resposta."));
        static bool tracerOnlyUnhandled = true;
        ImGui::Checkbox(ps2Tr("Only unhandled", "Só não tratadas"), &tracerOnlyUnhandled);
        if (ImGui::BeginTable("iop_rpc_tracer", 9,
                              ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable |
                                  ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp,
                              ImVec2(0, 220)))
        {
            ImGui::TableSetupColumn("Seq");
            ImGui::TableSetupColumn("SID");
            ImGui::TableSetupColumn(ps2Tr("Name", "Nome"));
            ImGui::TableSetupColumn("Rpc#");
            ImGui::TableSetupColumn("PC");
            ImGui::TableSetupColumn("Send");
            ImGui::TableSetupColumn("Recv");
            ImGui::TableSetupColumn("Send[0..15]");
            ImGui::TableSetupColumn("Recv[0..15]");
            ImGui::TableHeadersRow();

            for (const SifRpcDebugEvent &event : events)
            {
                const char *op = event.op ? event.op : "";
                if (std::strcmp(op, "CallRpc") != 0)
                {
                    continue;
                }
                const bool unhandled = (event.flags & kSifRpcDebugFlagUnhandled) != 0u;
                if (tracerOnlyUnhandled && !unhandled)
                {
                    continue;
                }

                const std::string sendPreview = rpcPreviewBytes(event.sendPreview, event.sendPreviewSize);
                const std::string recvPreview = rpcPreviewBytes(event.recvPreview, event.recvPreviewSize);

                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("%llu", static_cast<unsigned long long>(event.seq));
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.sid);
                ImGui::TableNextColumn();
                const std::string serviceName = iopRpcSidName(iopSnapshot, event.sid);
                ImGui::TextUnformatted(serviceName.c_str());
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.rpcNum);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.pc);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X/%u", event.sendBuf, event.sendSize);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X/%u", event.recvBuf, event.recvSize);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(sendPreview.c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(recvPreview.c_str());
            }
            ImGui::EndTable();
        }

        if (ImGui::BeginTable("rpc_history", 20,
                              ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable |
                                  ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp,
                              ImVec2(0, 360)))
        {
            ImGui::TableSetupColumn("Seq");
            ImGui::TableSetupColumn("Op");
            ImGui::TableSetupColumn("TID");
            ImGui::TableSetupColumn("PC");
            ImGui::TableSetupColumn("RA");
            ImGui::TableSetupColumn("SID");
            ImGui::TableSetupColumn(ps2Tr("Name", "Nome"));
            ImGui::TableSetupColumn("Rpc#");
            ImGui::TableSetupColumn(ps2Tr("Client", "Cliente"));
            ImGui::TableSetupColumn(ps2Tr("Server", "Servidor"));
            ImGui::TableSetupColumn("Send");
            ImGui::TableSetupColumn("SSize");
            ImGui::TableSetupColumn("Recv");
            ImGui::TableSetupColumn("RSize");
            ImGui::TableSetupColumn("ResultPtr");
            ImGui::TableSetupColumn(ps2Tr("Mode", "Modo"));
            ImGui::TableSetupColumn("EndFunc");
            ImGui::TableSetupColumn("EndParam");
            ImGui::TableSetupColumn("Sema");
            ImGui::TableSetupColumn("Flags");
            ImGui::TableHeadersRow();

            for (const SifRpcDebugEvent &event : events)
            {
                const char *op = event.op ? event.op : "";
                if (onlyCalls && std::strcmp(op, "CallRpc") != 0)
                {
                    continue;
                }
                if (hideBindNoise && std::strcmp(op, "CallRpc") != 0)
                {
                    continue;
                }

                const std::string flags = rpcDebugFlags(event.flags);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("%llu", static_cast<unsigned long long>(event.seq));
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(op);
                ImGui::TableNextColumn();
                ImGui::Text("%u", event.threadId);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.pc);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.ra);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.sid);
                ImGui::TableNextColumn();
                const std::string serviceName = iopRpcSidName(iopSnapshot, event.sid);
                ImGui::TextUnformatted(serviceName.c_str());
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.rpcNum);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.clientPtr);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.serverPtr);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.sendBuf);
                ImGui::TableNextColumn();
                ImGui::Text("%u", event.sendSize);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.recvBuf);
                ImGui::TableNextColumn();
                ImGui::Text("%u", event.recvSize);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.resultPtr);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.mode);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.endFunc);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.endParam);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", event.semaId);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(flags.c_str());
            }
            ImGui::EndTable();
        }
    }

    void drawPadBytes(const uint8_t *data, size_t size)
    {
        char bytes[3 * 32 + 1]{};
        const size_t count = std::min<size_t>(size, 32u);
        for (size_t i = 0; i < count; ++i)
        {
            std::snprintf(bytes + (i * 3), sizeof(bytes) - (i * 3), "%02X ", data[i]);
        }
        ImGui::TextUnformatted(bytes);
    }

    void drawPadTab()
    {
        const ps2_stubs::PadDebugSnapshot snapshot = ps2_stubs::getPadDebugSnapshot();

        ImGui::SeparatorText(ps2Tr("PAD global state", "Estado geral do controle"));
        ImGui::Text("override=%u readLogCount=%d", snapshot.overrideEnabled ? 1u : 0u, snapshot.readLogCount);
        ImGui::SameLine();
        ImGui::Text("override buttons=0x%04X lx=%u ly=%u rx=%u ry=%u",
                    snapshot.overrideButtons,
                    snapshot.overrideLx,
                    snapshot.overrideLy,
                    snapshot.overrideRx,
                    snapshot.overrideRy);
        ImGui::Text(ps2Tr("override pressed: %s", "apertados (forçado): %s"), pressedPadButtons(snapshot.overrideButtons).c_str());

        if (ImGui::BeginTable("pad_ports", 15, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable))
        {
            ImGui::TableSetupColumn(ps2Tr("Port", "Porta"));
            ImGui::TableSetupColumn("Slot");
            ImGui::TableSetupColumn(ps2Tr("Open", "Aberto"));
            ImGui::TableSetupColumn(ps2Tr("Mode", "Modo"));
            ImGui::TableSetupColumn(ps2Tr("Pressure", "Pressão"));
            ImGui::TableSetupColumn("Req");
            ImGui::TableSetupColumn("DMA");
            ImGui::TableSetupColumn("Read#");
            ImGui::TableSetupColumn("ReadAddr");
            ImGui::TableSetupColumn(ps2Tr("Source", "Origem"));
            ImGui::TableSetupColumn(ps2Tr("Buttons raw", "Botões (bruto)"));
            ImGui::TableSetupColumn(ps2Tr("Pressed", "Apertados"));
            ImGui::TableSetupColumn("LX/LY");
            ImGui::TableSetupColumn("RX/RY");
            ImGui::TableSetupColumn(ps2Tr("Mask", "Máscara"));
            ImGui::TableHeadersRow();

            for (size_t port = 0; port < ps2_stubs::kPadDebugPortCount; ++port)
            {
                for (size_t slot = 0; slot < ps2_stubs::kPadDebugSlotCount; ++slot)
                {
                    const ps2_stubs::PadDebugPortSnapshot &row = snapshot.ports[port][slot];
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::Text("%zu", port);
                    ImGui::TableNextColumn();
                    ImGui::Text("%zu", slot);
                    ImGui::TableNextColumn();
                    ImGui::Text("%u", row.open ? 1u : 0u);
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(row.analogMode ? "analog" : "digital");
                    ImGui::TableNextColumn();
                    ImGui::Text("%u", row.pressureEnabled ? 1u : 0u);
                    ImGui::TableNextColumn();
                    ImGui::Text("0x%08X", row.reqState);
                    ImGui::TableNextColumn();
                    ImGui::Text("0x%08X", row.dmaAddr);
                    ImGui::TableNextColumn();
                    ImGui::Text("%u", row.readCount);
                    ImGui::TableNextColumn();
                    ImGui::Text("0x%08X", row.lastReadDataAddr);
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(row.lastUsedOverride ? "override" : (row.lastUsedBackend ? "backend" : "fallback"));
                    ImGui::TableNextColumn();
                    ImGui::Text("0x%04X", row.lastButtons);
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(pressedPadButtons(row.lastButtons).c_str());
                    ImGui::TableNextColumn();
                    ImGui::Text("%u/%u", row.lx, row.ly);
                    ImGui::TableNextColumn();
                    ImGui::Text("%u/%u", row.rx, row.ry);
                    ImGui::TableNextColumn();
                    ImGui::Text("0x%04X", row.buttonMask);
                }
            }
            ImGui::EndTable();
        }

        ImGui::SeparatorText(ps2Tr("Last scePadRead bytes", "Últimos bytes do scePadRead"));
        for (size_t port = 0; port < ps2_stubs::kPadDebugPortCount; ++port)
        {
            for (size_t slot = 0; slot < ps2_stubs::kPadDebugSlotCount; ++slot)
            {
                const ps2_stubs::PadDebugPortSnapshot &row = snapshot.ports[port][slot];
                ImGui::Text("port=%zu slot=%zu ok=%u data:", port, slot, row.lastReadOk ? 1u : 0u);
                ImGui::SameLine();
                drawPadBytes(row.lastData, ps2_stubs::kPadDebugDataSize);
            }
        }

        ImGui::SeparatorText(ps2Tr("PS2 active-low button layout", "Ordem dos botões do PS2 (0 = apertado)"));
        ImGui::TextUnformatted(ps2Tr("byte[2:3] raw is active-low: 0 means pressed, 1 means released.", "byte[2:3]: 0 quer dizer apertado, 1 solto."));
        ImGui::TextUnformatted("bits: Select,L3,R3,Start,Up,Right,Down,Left,L2,R2,L1,R1,Triangle,Circle,Cross,Square");
    }

    void drawGsTab(PS2Runtime &runtime)
    {
        GSRegisters &regs = runtime.memory().gs();
        const GSDebugSnapshot gs = runtime.gs().getDebugSnapshot();

        ImGui::SeparatorText(ps2Tr("GS private registers", "Registradores privados do GS"));
        if (ImGui::BeginTable("gspriv", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable))
        {
            auto row64 = [](const char *name, uint64_t value)
            {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(name);
                ImGui::TableNextColumn();
                ImGui::Text("0x%016llX", static_cast<unsigned long long>(value));
                ImGui::TableNextColumn();
                ImGui::Text("%llu", static_cast<unsigned long long>(value));
                ImGui::TableNextColumn();
                ImGui::Text("lo=0x%08X hi=0x%08X", static_cast<uint32_t>(value), static_cast<uint32_t>(value >> 32));
            };
            ImGui::TableSetupColumn("Reg");
            ImGui::TableSetupColumn("Hex64");
            ImGui::TableSetupColumn("Dec");
            ImGui::TableSetupColumn("Split");
            ImGui::TableHeadersRow();
            row64("PMODE", regs.pmode);
            row64("SMODE2", regs.smode2);
            row64("DISPFB1", regs.dispfb1);
            row64("DISPLAY1", regs.display1);
            row64("DISPFB2", regs.dispfb2);
            row64("DISPLAY2", regs.display2);
            row64("BGCOLOR", regs.bgcolor);
            row64("CSR", regs.csr.load());
            row64("IMR", regs.imr);
            row64("BUSDIR", regs.busdir);
            row64("SIGLBLID", regs.siglblid);
            ImGui::EndTable();
        }

        ImGui::SeparatorText(ps2Tr("GS draw state", "Estado de desenho do GS"));
        ImGui::Text("PRIM type=%s iip=%u tme=%u fge=%u abe=%u aa1=%u fst=%u ctxt=%u fix=%u",
                    primTypeName(gs.prim.type), gs.prim.iip, gs.prim.tme, gs.prim.fge, gs.prim.abe,
                    gs.prim.aa1, gs.prim.fst, gs.prim.ctxt, gs.prim.fix);
        ImGui::Text("TEXA ta0=0x%02X aem=%u ta1=0x%02X | TEXCLUT cbw=%u cou=%u cov=%u",
                    gs.texa.ta0, gs.texa.aem ? 1u : 0u, gs.texa.ta1, gs.texclut.cbw, gs.texclut.cou, gs.texclut.cov);
        ImGui::Text("BITBLT sbp=%u sbw=%u spsm=0x%02X dbp=%u dbw=%u dpsm=0x%02X",
                    gs.bitbltbuf.sbp, gs.bitbltbuf.sbw, gs.bitbltbuf.spsm, gs.bitbltbuf.dbp, gs.bitbltbuf.dbw, gs.bitbltbuf.dpsm);
        ImGui::Text("TRXPOS ss=(%u,%u) ds=(%u,%u) dir=%u | TRXREG %ux%u TRXDIR=%u copied=%u/%u at=(%u,%u)",
                    gs.trxpos.ssax, gs.trxpos.ssay, gs.trxpos.dsax, gs.trxpos.dsay, gs.trxpos.dir,
                    gs.trxreg.rrw, gs.trxreg.rrh, gs.trxdir, gs.transferCopiedPixels, gs.transferTotalPixels,
                    gs.transferX, gs.transferY);
        ImGui::Text("Host presentation: has=%u size=%ux%u displayFbp=%u sourceFbp=%u preferred=%u lastDisplayBaseBytes=0x%08X localToHostPending=%zu",
                    gs.hasHostPresentationFrame ? 1u : 0u,
                    gs.hostPresentationWidth,
                    gs.hostPresentationHeight,
                    gs.hostPresentationDisplayFbp,
                    gs.hostPresentationSourceFbp,
                    gs.hostPresentationUsedPreferred ? 1u : 0u,
                    gs.lastDisplayBaseBytes,
                    gs.localToHostPendingBytes);
        ImGui::Text("Preferred source: has=%u frame fbp=%u fbw=%u psm=0x%02X destFbp=%u",
                    gs.hasPreferredDisplaySource ? 1u : 0u,
                    gs.preferredDisplaySourceFrame.fbp,
                    gs.preferredDisplaySourceFrame.fbw,
                    gs.preferredDisplaySourceFrame.psm,
                    gs.preferredDisplayDestFbp);

        drawGsContext("Context 0", gs.ctx[0]);
        drawGsContext("Context 1", gs.ctx[1]);

        ImGui::SeparatorText(ps2Tr("GS history", "Histórico do GS"));
        bool gsHistoryPaused = runtime.gs().isDebugHistoryPaused();
        std::vector<GSDebugHistoryEntry> history = runtime.gs().getDebugHistory();
        uint32_t latestFrame = 0u;
        if (!history.empty())
        {
            latestFrame = history.back().frameIndex;
        }

        static bool s_gsHistoryCurrentFrameOnly = false;
        static bool s_gsHistoryDrawsOnly = false;
        static std::string s_lastGsDumpPath;
        static std::string s_lastGsDumpError;

        ImGui::Text(ps2Tr("Ring entries: %zu / 512%s", "Entradas: %zu / 512%s"), history.size(), gsHistoryPaused ? " (paused)" : "");
        ImGui::SameLine();
        if (ImGui::Button(ps2Tr("Clear GS history", "Limpar histórico do GS")))
        {
            runtime.gs().clearDebugHistory();
            history.clear();
            latestFrame = 0u;
        }
        ImGui::SameLine();
        if (ImGui::Checkbox(ps2Tr("Pause capture", "Pausar captura"), &gsHistoryPaused))
        {
            runtime.gs().setDebugHistoryPaused(gsHistoryPaused);
        }
        ImGui::SameLine();
        if (ImGui::Button(ps2Tr("Dump GS TXT", "Gravar GS em TXT")))
        {
            s_lastGsDumpError.clear();
            const std::filesystem::path dumpPath = makeDebugDumpPath("gs_history", latestFrame);
            if (writeGsDebugDump(dumpPath, regs, gs, history, s_gsHistoryCurrentFrameOnly, s_gsHistoryDrawsOnly, latestFrame, s_lastGsDumpError))
            {
                s_lastGsDumpPath = dumpPath.string();
                ImGui::SetClipboardText(s_lastGsDumpPath.c_str());
            }
            else
            {
                s_lastGsDumpPath.clear();
            }
        }
        if (gsHistoryPaused)
        {
            ImGui::SameLine();
            ImGui::TextDisabled(ps2Tr("history capture stopped", "captura do histórico parada"));
        }

        ImGui::Checkbox(ps2Tr("Current frame only", "Só o quadro atual"), &s_gsHistoryCurrentFrameOnly);
        ImGui::SameLine();
        ImGui::Checkbox(ps2Tr("Draws only", "Só desenhos"), &s_gsHistoryDrawsOnly);
        if (!s_lastGsDumpPath.empty())
        {
            ImGui::TextDisabled(ps2Tr("Last dump copied to clipboard: %s", "Último arquivo copiado para a área de transferência: %s"), s_lastGsDumpPath.c_str());
        }
        if (!s_lastGsDumpError.empty())
        {
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), ps2Tr("Dump failed: %s", "Falha ao gravar: %s"), s_lastGsDumpError.c_str());
        }

        if (ImGui::BeginTable("gs_history", 16, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX, ImVec2(0, 260)))
        {
            ImGui::TableSetupColumn("Seq");
            ImGui::TableSetupColumn(ps2Tr("Frame", "Quadro"));
            ImGui::TableSetupColumn("Tick");
            ImGui::TableSetupColumn(ps2Tr("Kind", "Tipo"));
            ImGui::TableSetupColumn("Prim");
            ImGui::TableSetupColumn("Ctx");
            ImGui::TableSetupColumn("FBP/PSM");
            ImGui::TableSetupColumn("ZBP/PSM");
            ImGui::TableSetupColumn("TEST");
            ImGui::TableSetupColumn("ALPHA");
            ImGui::TableSetupColumn("TEX0");
            ImGui::TableSetupColumn("XY");
            ImGui::TableSetupColumn("Z");
            ImGui::TableSetupColumn("A");
            ImGui::TableSetupColumn("GIF/REG/XFER");
            ImGui::TableSetupColumn("Present");
            ImGui::TableHeadersRow();

            for (auto it = history.rbegin(); it != history.rend(); ++it)
            {
                const GSDebugHistoryEntry &row = *it;
                if (s_gsHistoryCurrentFrameOnly && row.frameIndex != latestFrame)
                {
                    continue;
                }
                if (s_gsHistoryDrawsOnly && row.kind != GSDebugEventKind::Draw)
                {
                    continue;
                }

                const uint64_t test = row.test;
                const uint64_t alpha = row.alpha;
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("%llu", static_cast<unsigned long long>(row.seq));
                ImGui::TableNextColumn();
                ImGui::Text("%u", row.frameIndex);
                ImGui::TableNextColumn();
                ImGui::Text("%llu", static_cast<unsigned long long>(row.vsyncTick));
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(gsDebugEventKindName(row.kind));
                ImGui::TableNextColumn();
                ImGui::Text("%s", primTypeName(row.prim.type));
                ImGui::TableNextColumn();
                ImGui::Text("%u", row.prim.ctxt ? 1u : 0u);
                ImGui::TableNextColumn();
                ImGui::Text("%u/%u/0x%02X", row.frame.fbp, row.frame.fbw, row.frame.psm);
                ImGui::TableNextColumn();
                ImGui::Text("%u/0x%02X m=%u", row.zbuf.zbp, row.zbuf.psm, row.zbuf.zmask ? 1u : 0u);
                ImGui::TableNextColumn();
                ImGui::Text("ATE=%llu ATST=%llu AREF=%02llX AFAIL=%llu ZTE=%llu ZTST=%llu",
                            (test >> 0) & 1ull,
                            (test >> 1) & 7ull,
                            (test >> 4) & 0xffull,
                            (test >> 12) & 3ull,
                            (test >> 16) & 1ull,
                            (test >> 17) & 3ull);
                ImGui::TableNextColumn();
                ImGui::Text("0x%016llX", static_cast<unsigned long long>(alpha));
                ImGui::TableNextColumn();
                ImGui::Text("tbp=%u psm=0x%02X %ux%u cbp=%u cpsm=0x%02X",
                            row.tex0.tbp0,
                            row.tex0.psm,
                            1u << row.tex0.tw,
                            1u << row.tex0.th,
                            row.tex0.cbp,
                            row.tex0.cpsm);
                ImGui::TableNextColumn();
                if (row.kind == GSDebugEventKind::Draw)
                    ImGui::Text("%.1f..%.1f / %.1f..%.1f", row.xMin, row.xMax, row.yMin, row.yMax);
                else
                    ImGui::TextUnformatted("-");
                ImGui::TableNextColumn();
                if (row.kind == GSDebugEventKind::Draw)
                    ImGui::Text("%.0f..%.0f", row.zMin, row.zMax);
                else
                    ImGui::TextUnformatted("-");
                ImGui::TableNextColumn();
                if (row.kind == GSDebugEventKind::Draw)
                    ImGui::Text("%u..%u", row.aMin, row.aMax);
                else
                    ImGui::TextUnformatted("-");
                ImGui::TableNextColumn();
                if (row.kind == GSDebugEventKind::GifTag)
                {
                    ImGui::Text("%s nloop=%u nreg=%u size=%u", gifFormatName(row.gifFlg), row.gifNloop, row.gifNreg, row.gifSizeBytes);
                }
                else if (row.kind == GSDebugEventKind::Register)
                {
                    ImGui::Text("%s(0x%02X)=0x%016llX", gsRegName(row.reg), row.reg, static_cast<unsigned long long>(row.regValue));
                }
                else if (row.kind == GSDebugEventKind::Transfer)
                {
                    ImGui::Text("TRXDIR=%u %ux%u pix=%u sbp=%u dbp=%u", row.trxdir, row.trxreg.rrw, row.trxreg.rrh, row.transferPixels, row.bitbltbuf.sbp, row.bitbltbuf.dbp);
                }
                else
                {
                    ImGui::TextUnformatted("-");
                }
                ImGui::TableNextColumn();
                if (row.kind == GSDebugEventKind::Present)
                {
                    ImGui::Text("%ux%u display=%u source=%u pref=%u", row.width, row.height, row.displayFbp, row.sourceFbp, row.usedPreferred ? 1u : 0u);
                }
                else
                {
                    ImGui::TextUnformatted("-");
                }
            }
            ImGui::EndTable();
        }
    }

    void drawFileCdTab(PS2Runtime &runtime)
    {
        (void)runtime;

        const PS2Runtime::IoPaths &ioPaths = PS2Runtime::getIoPaths();
        ImGui::SeparatorText(ps2Tr("Runtime IO paths", "Pastas do programa"));
        textPath("ELF", ioPaths.elfPath);
        textPath("ELF dir", ioPaths.elfDirectory);
        textPath("Host root", ioPaths.hostRoot);
        textPath("CD root", ioPaths.cdRoot);
        textPath("CD image", ioPaths.cdImage);
        textPath("MC root", ioPaths.mcRoot);

        bool pathsInitialized = false;
        std::filesystem::path hostBase;
        std::filesystem::path cdromBase;
        std::filesystem::path hostCwd;
        std::filesystem::path cdromCwd;
        std::string cwdDevice;
        {
            std::lock_guard<std::mutex> lock(g_ps2_path_mutex);
            pathsInitialized = g_ps2_paths_initialized;
            hostBase = g_host_base;
            cdromBase = g_cdrom_base;
            hostCwd = g_host_cwd;
            cdromCwd = g_cdrom_cwd;
            cwdDevice = g_ps2_cwd_device;
        }

        ImGui::SeparatorText(ps2Tr("PS2 path resolver", "Caminhos do PS2"));
        ImGui::Text("initialized=%u cwdDevice=%s", pathsInitialized ? 1u : 0u, cwdDevice.c_str());
        textPath("host base", hostBase);
        textPath("cdrom base", cdromBase);
        textPath("host cwd", hostCwd);
        textPath("cdrom cwd", cdromCwd);

        struct FdRow
        {
            int fd = 0;
            std::string device;
            std::string path;
        };

        std::vector<FdRow> fds;
        for (const PS2VfsDescriptorInfo &descriptor : runtime.vfs().descriptors())
        {
            fds.push_back({descriptor.descriptor, descriptor.device, descriptor.path});
        }
        std::sort(fds.begin(), fds.end(), [](const FdRow &a, const FdRow &b)
                  { return a.fd < b.fd; });

        ImGui::SeparatorText(ps2Tr("FileIO descriptors", "Arquivos abertos"));
        ImGui::Text(ps2Tr("Open VFS descriptors: %zu", "Descritores abertos: %zu"), fds.size());
        if (ImGui::BeginTable("fileio_fds", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable, ImVec2(0, 90)))
        {
            ImGui::TableSetupColumn("FD");
            ImGui::TableSetupColumn(ps2Tr("Device", "Dispositivo"));
            ImGui::TableSetupColumn(ps2Tr("Path", "Caminho"));
            ImGui::TableHeadersRow();
            for (const FdRow &row : fds)
            {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("%d", row.fd);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(row.device.c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(row.path.c_str());
            }
            ImGui::EndTable();
        }

        const ps2_stubs::CdDebugSnapshot cd = ps2_stubs::getCdDebugSnapshot();
        ImGui::SeparatorText(ps2Tr("CDVD / sceCd state", "Estado do CDVD / sceCd"));
        ImGui::Text("initialized=%u lastError=%d mode=0x%08X streamingLbn=0x%08X endLbn=0x%08X nextPseudoLbn=0x%08X",
                    cd.initialized ? 1u : 0u,
                    cd.lastError,
                    cd.mode,
                    cd.streamingLbn,
                    cd.streamingEndLbn,
                    cd.nextPseudoLbn);
        ImGui::Text("imageValid=%u imageSize=%llu leafIndexBuilt=%u leafIndex=%zu looseIndex=%zu registeredFiles=%zu",
                    cd.imageSizeValid ? 1u : 0u,
                    static_cast<unsigned long long>(cd.imageSizeBytes),
                    cd.leafIndexBuilt ? 1u : 0u,
                    cd.leafIndexCount,
                    cd.loosePathIndexCount,
                    cd.files.size());
        textPath("CD resolved root", cd.cdRoot);
        textPath("CD image path", cd.cdImage);
        textPath("CD image size path", cd.imageSizePath);
        textPath("CD leaf index root", cd.leafIndexRoot);

        if (ImGui::BeginTable("cd_files", 6, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY, ImVec2(0, 180)))
        {
            ImGui::TableSetupColumn(ps2Tr("Key", "Chave"));
            ImGui::TableSetupColumn(ps2Tr("Base LBN", "LBN inicial"));
            ImGui::TableSetupColumn(ps2Tr("End LBN", "LBN final"));
            ImGui::TableSetupColumn(ps2Tr("Sectors", "Setores"));
            ImGui::TableSetupColumn("Bytes");
            ImGui::TableSetupColumn(ps2Tr("Host path", "Caminho no PC"));
            ImGui::TableHeadersRow();
            for (const ps2_stubs::CdDebugFileEntry &row : cd.files)
            {
                const uint32_t endLbn = row.baseLbn + row.sectors;
                const std::string hostPath = pathToString(row.hostPath);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(row.key.c_str());
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.baseLbn);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", endLbn);
                ImGui::TableNextColumn();
                ImGui::Text("%u", row.sectors);
                ImGui::TableNextColumn();
                ImGui::Text("%u", row.sizeBytes);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(hostPath.c_str());
            }
            ImGui::EndTable();
        }

        const ps2_stubs::MemoryCardDebugSnapshot mc = ps2_stubs::getMemoryCardDebugSnapshot();
        ImGui::SeparatorText(ps2Tr("Memory card state", "Estado do memory card"));
        ImGui::Text("lastCmd=0x%X lastResult=%d nextFd=%d cvCursor=%d openFiles=%zu",
                    mc.lastCmd,
                    mc.lastResult,
                    mc.nextFd,
                    mc.cvFileCursor,
                    mc.openFiles.size());

        if (ImGui::BeginTable("mc_ports", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable))
        {
            ImGui::TableSetupColumn(ps2Tr("Port", "Porta"));
            ImGui::TableSetupColumn(ps2Tr("Formatted", "Formatado"));
            ImGui::TableSetupColumn(ps2Tr("Current dir", "Pasta atual"));
            ImGui::TableSetupColumn(ps2Tr("Host root", "Pasta no PC"));
            ImGui::TableHeadersRow();
            for (const ps2_stubs::MemoryCardDebugPort &port : mc.ports)
            {
                const std::string root = pathToString(port.rootPath);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("%d", port.port);
                ImGui::TableNextColumn();
                ImGui::Text("%u", port.formatted ? 1u : 0u);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(port.currentDir.c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(root.c_str());
            }
            ImGui::EndTable();
        }

        if (ImGui::BeginTable("mc_open_files", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY, ImVec2(0, 120)))
        {
            ImGui::TableSetupColumn("FD");
            ImGui::TableSetupColumn(ps2Tr("Port", "Porta"));
            ImGui::TableSetupColumn(ps2Tr("Host path", "Caminho no PC"));
            ImGui::TableHeadersRow();
            for (const ps2_stubs::MemoryCardDebugOpenFile &row : mc.openFiles)
            {
                const std::string path = pathToString(row.hostPath);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("%d", row.fd);
                ImGui::TableNextColumn();
                ImGui::Text("%d", row.port);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(path.c_str());
            }
            ImGui::EndTable();
        }
    }

    void drawIoTab(PS2Runtime &runtime)
    {
        PS2Memory &mem = runtime.memory();
        ImGui::SeparatorText(ps2Tr("DMA/VIF/GIF IO registers", "Registradores de DMA/VIF/GIF"));
        struct RegRow
        {
            const char *name;
            uint32_t addr;
        };
        static constexpr RegRow rows[] = {
            {"D_STAT", 0x1000e010u},
            {"VIF0_STAT", 0x10003800u},
            {"VIF0_FBRST", 0x10003810u},
            {"VIF0_ERR", 0x10003830u},
            {"VIF1_STAT", 0x10003c00u},
            {"VIF1_FBRST", 0x10003c10u},
            {"VIF1_ERR", 0x10003c30u},
            {"VIF0_CHCR", 0x10008000u},
            {"VIF0_MADR", 0x10008010u},
            {"VIF0_QWC", 0x10008020u},
            {"VIF0_TADR", 0x10008030u},
            {"VIF1_CHCR", 0x10009000u},
            {"VIF1_MADR", 0x10009010u},
            {"VIF1_QWC", 0x10009020u},
            {"VIF1_TADR", 0x10009030u},
            {"GIF_CHCR", 0x1000a000u},
            {"GIF_MADR", 0x1000a010u},
            {"GIF_QWC", 0x1000a020u},
            {"GIF_TADR", 0x1000a030u},
            {"IPU_FROM_CHCR", 0x1000b000u},
            {"IPU_TO_CHCR", 0x1000b400u},
        };

        if (ImGui::BeginTable("ioregs", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable))
        {
            ImGui::TableSetupColumn(ps2Tr("Name", "Nome"));
            ImGui::TableSetupColumn(ps2Tr("Addr", "Endereço"));
            ImGui::TableSetupColumn(ps2Tr("Value", "Valor"));
            ImGui::TableHeadersRow();
            for (const auto &row : rows)
            {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(row.name);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", row.addr);
                ImGui::TableNextColumn();
                ImGui::Text("0x%08X", mem.readIORegister(row.addr));
            }
            ImGui::EndTable();
        }
    }

    bool writeRuntimeLogDump(const std::filesystem::path &path,
                             const std::vector<ps2_log::RuntimeLogEntry> &entries,
                             ImGuiTextFilter *filter,
                             std::string &error)
    {
        try
        {
            std::ofstream out(path, std::ios::out | std::ios::trunc);
            if (!out.is_open())
            {
                error = "failed to open dump path";
                return false;
            }

            out << "PS2 runtime log dump\n";
            out << "entries=" << entries.size() << "\n";
            out << "filter=" << (filter && filter->IsActive() ? filter->InputBuf : "<none>") << "\n";
            out << "ps2_log_txt=" << ps2_log::log_path() << "\n";
            out << "\n";
            out << "seq\ttext\n";

            for (const ps2_log::RuntimeLogEntry &entry : entries)
            {
                if (filter && filter->IsActive() && !filter->PassFilter(entry.text.c_str()))
                {
                    continue;
                }
                out << entry.seq << '\t' << entry.text;
                if (entry.text.empty() || entry.text.back() != '\n')
                {
                    out << '\n';
                }
            }
            return true;
        }
        catch (const std::exception &e)
        {
            error = e.what();
            return false;
        }
    }

    void drawLogsTab()
    {
        static ImGuiTextFilter s_logFilter;
        static bool s_autoScroll = true;
        static bool s_wrapText = false;
        static bool s_latestFirst = false;
        static std::string s_lastLogDumpPath;
        static std::string s_lastLogDumpError;

        bool paused = ps2_log::is_runtime_log_paused();
        std::vector<ps2_log::RuntimeLogEntry> entries = ps2_log::snapshot_runtime_log_entries();

        ImGui::SeparatorText(ps2Tr("Runtime log ring buffer", "Registro do programa"));
        ImGui::Text(ps2Tr("Entries: %zu / %zu%s", "Entradas: %zu / %zu%s"), entries.size(), ps2_log::kMaxRuntimeLogEntries, paused ? " (paused)" : "");
        ImGui::TextDisabled(ps2Tr("Captures RUNTIME_LOG(...) calls. Direct std::cerr/std::cout writes are still console-only unless routed through RUNTIME_LOG.", "Guarda as chamadas de RUNTIME_LOG(...). O que é escrito direto em std::cerr/std::cout só aparece no console."));
        ImGui::TextDisabled(ps2Tr("Aggressive call trace file: %s", "Arquivo do rastro completo de chamadas: %s"), ps2_log::log_path().c_str());

        if (ImGui::Button(ps2Tr("Clear logs", "Limpar registro")))
        {
            ps2_log::clear_runtime_log_entries();
            entries.clear();
        }
        ImGui::SameLine();
        if (ImGui::Checkbox(ps2Tr("Pause capture", "Pausar captura"), &paused))
        {
            ps2_log::set_runtime_log_paused(paused);
        }
        ImGui::SameLine();
        ImGui::Checkbox(ps2Tr("Auto-scroll", "Rolar sozinho"), &s_autoScroll);
        ImGui::SameLine();
        ImGui::Checkbox(ps2Tr("Wrap", "Quebrar linhas"), &s_wrapText);
        ImGui::SameLine();
        ImGui::Checkbox(ps2Tr("Latest first", "Mais novos primeiro"), &s_latestFirst);

        s_logFilter.Draw("Filter", 260.0f);
        ImGui::SameLine();
        if (ImGui::Button(ps2Tr("Copy visible", "Copiar visíveis")))
        {
            std::ostringstream out;
            auto appendEntry = [&](const ps2_log::RuntimeLogEntry &entry)
            {
                if (s_logFilter.IsActive() && !s_logFilter.PassFilter(entry.text.c_str()))
                {
                    return;
                }
                out << entry.seq << '\t' << entry.text;
                if (entry.text.empty() || entry.text.back() != '\n')
                {
                    out << '\n';
                }
            };

            if (s_latestFirst)
            {
                for (auto it = entries.rbegin(); it != entries.rend(); ++it)
                {
                    appendEntry(*it);
                }
            }
            else
            {
                for (const ps2_log::RuntimeLogEntry &entry : entries)
                {
                    appendEntry(entry);
                }
            }
            const std::string text = out.str();
            ImGui::SetClipboardText(text.c_str());
        }
        ImGui::SameLine();
        if (ImGui::Button(ps2Tr("Dump logs TXT", "Gravar registro em TXT")))
        {
            s_lastLogDumpError.clear();
            const std::filesystem::path dumpPath = makeDebugDumpPath("runtime_log", 0u);
            if (writeRuntimeLogDump(dumpPath, entries, &s_logFilter, s_lastLogDumpError))
            {
                s_lastLogDumpPath = dumpPath.string();
                ImGui::SetClipboardText(s_lastLogDumpPath.c_str());
            }
            else
            {
                s_lastLogDumpPath.clear();
            }
        }

        if (!s_lastLogDumpPath.empty())
        {
            ImGui::TextDisabled(ps2Tr("Last dump: %s", "Último arquivo: %s"), s_lastLogDumpPath.c_str());
        }
        if (!s_lastLogDumpError.empty())
        {
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), ps2Tr("Dump failed: %s", "Falha ao gravar: %s"), s_lastLogDumpError.c_str());
        }

        ImGui::Separator();
        const ImGuiTableFlags tableFlags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX;
        if (ImGui::BeginTable("runtime_logs", 2, tableFlags, ImVec2(0, 430)))
        {
            ImGui::TableSetupColumn("Seq", ImGuiTableColumnFlags_WidthFixed, 80.0f);
            ImGui::TableSetupColumn(ps2Tr("Text", "Texto"), ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableHeadersRow();

            auto drawEntry = [&](const ps2_log::RuntimeLogEntry &entry)
            {
                if (s_logFilter.IsActive() && !s_logFilter.PassFilter(entry.text.c_str()))
                {
                    return;
                }

                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("%llu", static_cast<unsigned long long>(entry.seq));
                ImGui::TableNextColumn();
                if (s_wrapText)
                {
                    ImGui::TextWrapped("%s", entry.text.c_str());
                }
                else
                {
                    ImGui::TextUnformatted(entry.text.c_str());
                }
            };

            if (s_latestFirst)
            {
                for (auto it = entries.rbegin(); it != entries.rend(); ++it)
                {
                    drawEntry(*it);
                }
            }
            else
            {
                for (const ps2_log::RuntimeLogEntry &entry : entries)
                {
                    drawEntry(entry);
                }
            }

            if (s_autoScroll && !s_latestFirst && ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 4.0f)
            {
                ImGui::SetScrollHereY(1.0f);
            }
            ImGui::EndTable();
        }
    }

#endif
}
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
// Fonte da interface: Segoe UI do Windows; sem ela fica a fonte embutida que o rlImGuiBeginInitImGui ja carregou.
static void loadUiFont()
{
#if defined(_WIN32)
    const char *windir = std::getenv("WINDIR");
    const std::string path = std::string(windir ? windir : "C:/Windows") + "/Fonts/segoeui.ttf";
    if (!std::filesystem::exists(path))
        return;
    ImGuiIO &io = ImGui::GetIO();
    ImFontConfig cfg;
    cfg.OversampleH = 2;
    cfg.PixelSnapH = true;
    float size = 17.0f;
    if (!IsWindowState(FLAG_WINDOW_HIGHDPI))
        size = std::ceil(size * GetWindowScaleDPI().y);
    io.Fonts->Clear();
    if (!io.Fonts->AddFontFromFileTTF(path.c_str(), size, &cfg, io.Fonts->GetGlyphRangesDefault()))
        io.Fonts->AddFontDefault();
#endif
}

// Tema escuro com cantos arredondados e laranja de destaque (F1 e F2).
static void applyUiStyle()
{
    ImGui::StyleColorsDark();
    ImGuiStyle &st = ImGui::GetStyle();
    st.WindowRounding = 10.0f;
    st.ChildRounding = 8.0f;
    st.FrameRounding = 6.0f;
    st.PopupRounding = 8.0f;
    st.ScrollbarRounding = 8.0f;
    st.GrabRounding = 6.0f;
    st.TabRounding = 6.0f;
    st.WindowPadding = ImVec2(16.0f, 14.0f);
    st.FramePadding = ImVec2(10.0f, 5.0f);
    st.ItemSpacing = ImVec2(10.0f, 8.0f);
    st.ItemInnerSpacing = ImVec2(8.0f, 6.0f);
    st.GrabMinSize = 12.0f;
    st.WindowBorderSize = 1.0f;
    st.FrameBorderSize = 0.0f;
    st.TabBorderSize = 0.0f;
    st.WindowTitleAlign = ImVec2(0.5f, 0.5f);
    st.SeparatorTextBorderSize = 2.0f;
    st.SeparatorTextPadding = ImVec2(12.0f, 4.0f);

    const ImVec4 accent(0.81f, 0.20f, 0.26f, 1.0f); // the crimson of the logo
    auto withAlpha = [](ImVec4 c, float a) { c.w = a; return c; };
    ImVec4 *c = st.Colors;
    c[ImGuiCol_Text] = ImVec4(0.93f, 0.93f, 0.95f, 1.0f);
    c[ImGuiCol_TextDisabled] = ImVec4(0.680f, 0.550f, 0.590f, 1.0f);
    c[ImGuiCol_WindowBg] = ImVec4(0.085f, 0.045f, 0.060f, 0.97f);
    c[ImGuiCol_ChildBg] = ImVec4(0.120f, 0.060f, 0.080f, 1.0f);
    c[ImGuiCol_PopupBg] = ImVec4(0.110f, 0.055f, 0.075f, 0.98f);
    c[ImGuiCol_Border] = ImVec4(0.440f, 0.230f, 0.280f, 0.70f);
    c[ImGuiCol_FrameBg] = ImVec4(0.200f, 0.095f, 0.130f, 1.0f);
    c[ImGuiCol_FrameBgHovered] = ImVec4(0.280f, 0.130f, 0.180f, 1.0f);
    c[ImGuiCol_FrameBgActive] = ImVec4(0.350f, 0.160f, 0.220f, 1.0f);
    c[ImGuiCol_TitleBg] = ImVec4(0.160f, 0.050f, 0.080f, 1.0f);
    c[ImGuiCol_TitleBgActive] = ImVec4(0.380f, 0.070f, 0.130f, 1.0f);
    c[ImGuiCol_TitleBgCollapsed] = ImVec4(0.160f, 0.050f, 0.080f, 0.80f);
    c[ImGuiCol_MenuBarBg] = ImVec4(0.140f, 0.060f, 0.090f, 1.0f);
    c[ImGuiCol_CheckMark] = accent;
    c[ImGuiCol_SliderGrab] = accent;
    c[ImGuiCol_SliderGrabActive] = ImVec4(0.930f, 0.360f, 0.410f, 1.0f);
    c[ImGuiCol_Button] = ImVec4(0.270f, 0.110f, 0.160f, 1.0f);
    c[ImGuiCol_ButtonHovered] = withAlpha(accent, 0.75f);
    c[ImGuiCol_ButtonActive] = accent;
    c[ImGuiCol_Header] = withAlpha(accent, 0.30f);
    c[ImGuiCol_HeaderHovered] = withAlpha(accent, 0.50f);
    c[ImGuiCol_HeaderActive] = withAlpha(accent, 0.70f);
    c[ImGuiCol_Separator] = withAlpha(accent, 0.45f);
    c[ImGuiCol_SeparatorHovered] = withAlpha(accent, 0.70f);
    c[ImGuiCol_SeparatorActive] = accent;
    c[ImGuiCol_ResizeGrip] = withAlpha(accent, 0.25f);
    c[ImGuiCol_ResizeGripHovered] = withAlpha(accent, 0.60f);
    c[ImGuiCol_ResizeGripActive] = accent;
    c[ImGuiCol_Tab] = ImVec4(0.180f, 0.080f, 0.110f, 1.0f);
    c[ImGuiCol_TabHovered] = withAlpha(accent, 0.70f);
    c[ImGuiCol_TabSelected] = ImVec4(0.650f, 0.130f, 0.200f, 1.0f);
    c[ImGuiCol_TabSelectedOverline] = accent;
    c[ImGuiCol_TabDimmed] = ImVec4(0.140f, 0.060f, 0.090f, 1.0f);
    c[ImGuiCol_TabDimmedSelected] = ImVec4(0.380f, 0.100f, 0.150f, 1.0f);
    c[ImGuiCol_PlotHistogram] = accent;
    c[ImGuiCol_TableHeaderBg] = ImVec4(0.190f, 0.080f, 0.120f, 1.0f);
    c[ImGuiCol_TextSelectedBg] = withAlpha(accent, 0.35f);
    c[ImGuiCol_NavCursor] = accent;
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0.04f, 0.0f, 0.02f, 0.60f);
}
#endif

void PS2DebugPanel::initialize()
{
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
    if (!m_initialized)
    {
        // como o rlImGuiSetup, mas com a Segoe UI (Latin-1) no lugar da fonte embutida do ImGui e o tema do F1
        rlImGuiBeginInitImGui();
        loadUiFont();
        applyUiStyle();
        rlImGuiEndInitImGui();
        m_initialized = true;
    }
#endif
}

void PS2DebugPanel::shutdown()
{
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
    if (m_initialized)
    {
        rlImGuiShutdown();
        m_initialized = false;
    }
#endif
}

// Janela de configuracoes (F1), estilo BT3-Recomp: as opcoes de imagem valem na hora; "Salvar" grava em
// <pasta do ELF>/ps2recomp_settings.ini (ps2_video_settings.h).
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
// Aba "Controles" do F1: dispositivo, zona morta e teclas/botoes de cada jogador, com teste ao vivo.
static void drawControlsTab()
{
    struct Capture
    {
        bool active = false;
        int player = 0;
        int kind = 0; // 0 tecla, 1 tecla de analogico, 2 botao de controle
        int index = 0;
    };
    static Capture cap;
    static const uint16_t masks[kPadButtonCount] = {1u << 4, 1u << 6, 1u << 7, 1u << 5, 1u << 14, 1u << 13, 1u << 15, 1u << 12,
                                                    1u << 10, 1u << 11, 1u << 8, 1u << 9, 1u << 1, 1u << 2, 1u << 0, 1u << 3};

    if (!ImGui::BeginTabBar("pad-players"))
        return;
    for (int p = 0; p < kPadPlayers; ++p)
    {
        char tab[16];
        std::snprintf(tab, sizeof(tab), ps2Tr("Player %d", "Jogador %d"), p + 1);
        if (!ImGui::BeginTabItem(tab))
            continue;
        Ps2PadPlayerConfig &c = ps2PadConfig(p);
        ImGui::PushID(p);

        ImGui::SeparatorText(ps2Tr("Device", "Dispositivo"));
        ImGui::Checkbox(ps2Tr("Use the keyboard", "Usar teclado"), &c.useKeyboard);
        const char *preview = ps2Tr("None", "Nenhum");
        char previewBuf[96];
        if (c.gamepad >= 0)
        {
            std::snprintf(previewBuf, sizeof(previewBuf), ps2Tr("Controller %d - %s", "Controle %d - %s"), c.gamepad + 1,
                          IsGamepadAvailable(c.gamepad) ? GetGamepadName(c.gamepad) : ps2Tr("(disconnected)", "(desconectado)"));
            preview = previewBuf;
        }
        if (ImGui::BeginCombo(ps2Tr("Controller", "Controle"), preview))
        {
            if (ImGui::Selectable(ps2Tr("None", "Nenhum"), c.gamepad < 0))
                c.gamepad = -1;
            for (int i = 0; i < 4; ++i)
            {
                char item[96];
                std::snprintf(item, sizeof(item), ps2Tr("Controller %d - %s", "Controle %d - %s"), i + 1, IsGamepadAvailable(i) ? GetGamepadName(i) : ps2Tr("(disconnected)", "(desconectado)"));
                if (ImGui::Selectable(item, c.gamepad == i))
                    c.gamepad = i;
            }
            ImGui::EndCombo();
        }
        ImGui::SliderFloat(ps2Tr("Stick dead zone", "Zona morta dos analógicos"), &c.deadzone, 0.0f, 0.5f, "%.2f");

        ImGui::SeparatorText(ps2Tr("Live test", "Teste ao vivo"));
        const Ps2PadSample live = ps2PadConfigPoll(p, true);
        std::string pressed;
        for (int i = 0; i < kPadButtonCount; ++i)
            if (!(live.buttons & masks[i]))
                pressed += std::string(ps2PadButtonName(i)) + "  ";
        ImGui::Text(ps2Tr("Buttons: %s", "Botões: %s"), pressed.empty() ? "-" : pressed.c_str());
        ImGui::Text(ps2Tr("Left stick: %3d %3d    right: %3d %3d", "Analógico esq.: %3d %3d    dir.: %3d %3d"), live.lx, live.ly, live.rx, live.ry);

        ImGui::SeparatorText(ps2Tr("Buttons", "Botões"));
        ImGui::TextDisabled(ps2Tr("Click and press the new key/button. Esc cancels, Backspace/Delete clears.", "Clique e aperte a tecla/botão novo. Esc cancela, Backspace/Delete remove."));
        if (ImGui::BeginTable("binds", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV))
        {
            ImGui::TableSetupColumn("PS2", ImGuiTableColumnFlags_WidthFixed, 130.0f);
            ImGui::TableSetupColumn(ps2Tr("Keyboard", "Teclado"));
            ImGui::TableSetupColumn(ps2Tr("Controller", "Controle"));
            ImGui::TableHeadersRow();
            for (int i = 0; i < kPadButtonCount; ++i)
            {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextUnformatted(ps2PadButtonName(i));
                ImGui::TableSetColumnIndex(1);
                ImGui::PushID(i);
                const bool capKey = cap.active && cap.player == p && cap.kind == 0 && cap.index == i;
                if (ImGui::Button(capKey ? ps2Tr("Press a key...", "Pressione uma tecla...") : ps2KeyName(c.key[i]).c_str(), ImVec2(-1.0f, 0.0f)))
                {
                    while (GetKeyPressed()) {}
                    cap = {true, p, 0, i};
                }
                ImGui::TableSetColumnIndex(2);
                ImGui::PushID(1000);
                const bool capPad = cap.active && cap.player == p && cap.kind == 2 && cap.index == i;
                if (ImGui::Button(capPad ? ps2Tr("Press a button...", "Pressione um botão...") : ps2GamepadButtonName(c.padButton[i]).c_str(), ImVec2(-1.0f, 0.0f)))
                {
                    // (borda de subida: nada para limpar)
                    cap = {true, p, 2, i};
                }
                ImGui::PopID();
                ImGui::PopID();
            }
            ImGui::EndTable();
        }

        ImGui::SeparatorText(ps2Tr("Sticks on the keyboard", "Analógicos pelo teclado"));
        if (ImGui::BeginTable("sticks", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV))
        {
            for (int i = 0; i < kStickKeyCount; ++i)
            {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextUnformatted(ps2PadStickKeyName(i));
                ImGui::TableSetColumnIndex(1);
                ImGui::PushID(2000 + i);
                const bool capStick = cap.active && cap.player == p && cap.kind == 1 && cap.index == i;
                if (ImGui::Button(capStick ? ps2Tr("Press a key...", "Pressione uma tecla...") : ps2KeyName(c.stickKey[i]).c_str(), ImVec2(-1.0f, 0.0f)))
                {
                    while (GetKeyPressed()) {}
                    cap = {true, p, 1, i};
                }
                ImGui::PopID();
            }
            ImGui::EndTable();
        }

        if (ImGui::Button(ps2Tr("Restore this player's defaults", "Restaurar padrão deste jogador")))
        {
            ps2PadConfigReset(p);
            cap.active = false;
        }

        // captura da proxima tecla/botao
        if (cap.active && cap.player == p)
        {
            bool done = false;
            int value = 0;
            if (cap.kind == 2)
            {
                int b = 0; // so conta um botao que ACABOU de ser apertado (GetGamepadButtonPressed devolve o botao enquanto segurado)
                for (int g = 0; g < 4 && !b; ++g)
                    for (int bt = 1; bt <= 17 && IsGamepadAvailable(g); ++bt)
                        if (IsGamepadButtonPressed(g, bt)) { b = bt; break; }
                if (IsKeyPressed(KEY_ESCAPE))
                    done = true, value = c.padButton[cap.index];
                else if (IsKeyPressed(KEY_BACKSPACE) || IsKeyPressed(KEY_DELETE))
                    done = true, value = 0;
                else if (b > 0)
                    done = true, value = b;
            }
            else
            {
                const int k = GetKeyPressed();
                if (k == KEY_ESCAPE)
                    done = true, value = cap.kind == 0 ? c.key[cap.index] : c.stickKey[cap.index];
                else if (k == KEY_BACKSPACE || k == KEY_DELETE)
                    done = true, value = 0;
                else if (k > 0)
                    done = true, value = k;
            }
            if (done)
            {
                if (cap.kind == 0)
                    c.key[cap.index] = value;
                else if (cap.kind == 1)
                    c.stickKey[cap.index] = value;
                else
                    c.padButton[cap.index] = value;
                cap.active = false;
            }
        }
        ImGui::PopID();
        ImGui::EndTabItem();
    }
    ImGui::EndTabBar();
}
#endif

#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
// The options that change the game itself (60/120 fps, widescreen) and the memory card: they are taken when the game
// starts. The first two are experimental: a window says so, and its OK can only be pressed after five seconds.
static int g_askKind = -1; // 0 widescreen, 1 frames per second
static int g_askValue = 0;
static double g_askSince = 0.0;
static bool g_openRestart = false;
static std::string g_cardError;

static bool restartPending()
{
    return g_ps2FpsNext != ps2VideoSettings().fps || g_ps2WideNext != g_ps2Widescreen || g_ps2Card100Next != g_ps2Card100;
}

static void setAsked(int kind, int value)
{
    if (kind == 0)
        g_ps2WideNext = value != 0;
    else
        g_ps2FpsNext = value;
    if (restartPending())
        g_openRestart = true;
}

static void askExperimental(int kind, int value)
{
    const bool experimental = kind == 0 ? value != 0 : value > 30;
    const bool inUse = kind == 0 ? (value != 0) == g_ps2Widescreen.load() : value == ps2VideoSettings().fps.load();
    if (!experimental || inUse)
    {
        setAsked(kind, value);
        return;
    }
    g_askKind = kind;
    g_askValue = value;
    g_askSince = -1.0;
}

static void drawRestartPopups()
{
    const ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    const ImGuiWindowFlags flags = ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove;
    if (g_askKind >= 0 && g_askSince < 0.0)
    {
        g_askSince = ImGui::GetTime();
        ImGui::OpenPopup("###experimental");
    }
    ImGui::SetNextWindowPos(center, ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal(ps2Tr("Experimental option###experimental", "Opção experimental###experimental"), nullptr, flags))
    {
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 460.0f);
        if (g_askKind == 0)
            ImGui::TextUnformatted(ps2Tr("Widescreen (16:9) is experimental.", "O widescreen (16:9) é experimental."));
        else
            ImGui::Text(ps2Tr("%d frames per second is experimental.", "%d quadros por segundo é experimental."), g_askValue);
        ImGui::Spacing();
        ImGui::TextUnformatted(ps2Tr("The game was made for 4:3 and 30 frames per second. With this option some things may look or behave "
                                     "wrong: scenes, effects, menus, hits, or even a crash. If something goes wrong, turn it off here.",
                                     "O jogo foi feito para 4:3 e 30 quadros por segundo. Com esta opção algumas coisas podem aparecer ou "
                                     "funcionar errado: cenas, efeitos, menus, golpes, ou até o jogo fechar. Se algo der errado, desligue aqui."));
        ImGui::Spacing();
        ImGui::TextUnformatted(ps2Tr("It is applied when the game starts again.", "Ela só é aplicada quando o jogo é reiniciado."));
        ImGui::PopTextWrapPos();
        ImGui::Spacing();
        const double left = 5.0 - (ImGui::GetTime() - g_askSince);
        char ok[32];
        if (left > 0.0)
            std::snprintf(ok, sizeof(ok), "OK (%d)###ok", static_cast<int>(std::ceil(left)));
        else
            std::snprintf(ok, sizeof(ok), "OK###ok");
        ImGui::BeginDisabled(left > 0.0);
        if (ImGui::Button(ok, ImVec2(140.0f, 0.0f)))
        {
            setAsked(g_askKind, g_askValue);
            g_askKind = -1;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button(ps2Tr("Cancel", "Cancelar"), ImVec2(140.0f, 0.0f)))
        {
            g_askKind = -1;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    if (g_openRestart)
    {
        g_openRestart = false;
        ImGui::OpenPopup("###restart");
    }
    ImGui::SetNextWindowPos(center, ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal(ps2Tr("Restart the game###restart", "Reiniciar o jogo###restart"), nullptr, flags))
    {
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 460.0f);
        ImGui::TextUnformatted(ps2Tr("The game has to restart to apply the change. What was not saved on the memory card is lost.",
                                     "O jogo precisa reiniciar para aplicar a mudança. O que não foi salvo no memory card se perde."));
        ImGui::PopTextWrapPos();
        ImGui::Spacing();
        if (ImGui::Button(ps2Tr("Restart now", "Reiniciar agora"), ImVec2(180.0f, 0.0f)))
        {
            ps2VideoSettingsAutoSave();
            ps2AskRestart(); // the main loop (ps2_runtime.cpp) closes the game and main.cpp starts it again
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button(ps2Tr("Save my game first", "Salvar meu jogo antes"), ImVec2(200.0f, 0.0f)))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}

// The 100% save (a memory card folder, as PCSX2 and mymc make) comes with the program, in save100 next to it (res/save100
// in the sources). It is copied once to <game folder>/card100, so the original and the normal card are never written to.
static bool installCard100(std::filesystem::path from)
{
    namespace fs = std::filesystem;
    static const char *const kSave = "BESLES-55605NARUTO5";
    std::error_code ec;
    if (!fs::is_regular_file(from / kSave, ec) && fs::is_directory(from / kSave, ec))
        from /= kSave;
    if (!fs::is_regular_file(from / kSave, ec) || !fs::is_regular_file(from / "icon.sys", ec))
        return false;
    const fs::path to = PS2Runtime::getIoPaths().elfDirectory / "card100" / "mc0" / kSave;
    fs::create_directories(to, ec);
    fs::copy(from, to, fs::copy_options::overwrite_existing, ec);
    return !ec && fs::is_regular_file(to / kSave, ec);
}

static void drawCard100()
{
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path game = PS2Runtime::getIoPaths().elfDirectory;
    bool on = g_ps2Card100Next.load();
    if (ImGui::Checkbox(ps2Tr("Use the 100% save (everything unlocked)", "Usar o save 100% (tudo desbloqueado)"), &on))
    {
        g_cardError.clear();
        bool ready = !on || fs::is_directory(game / "card100" / "mc0" / "BESLES-55605NARUTO5", ec);
        if (!ready) // next to the program, put there with it
            ready = installCard100(game.parent_path() / "save100") || installCard100(game / "save100");
        if (!ready)
        {
            const std::string dir = ps2PickFolder(ps2Tr("Folder of the 100% save (BESLES-55605NARUTO5)", "Pasta do save 100% (BESLES-55605NARUTO5)"));
            if (!dir.empty())
            {
                ready = installCard100(fs::path(std::u8string(dir.begin(), dir.end())));
                if (!ready)
                    g_cardError = ps2Tr("That folder does not hold a save of this game.", "Essa pasta não tem um save deste jogo.");
            }
        }
        if (ready)
        {
            g_ps2Card100Next = on;
            if (restartPending())
                g_openRestart = true;
        }
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("%s", ps2Tr("A second memory card with everything unlocked. Your normal save is not touched:\nturn this off to have it back.",
                                      "Um segundo memory card com tudo desbloqueado. O seu save normal não é alterado:\ndesligue para voltar a ele."));
    if (!g_cardError.empty())
        ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "%s", g_cardError.c_str());
}
#endif

void PS2DebugPanel::drawSettings()
{
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
    Ps2VideoSettings &s = ps2VideoSettings();
    // abre sempre no meio da tela (e volta para o meio quando a janela do jogo muda de tamanho, ex. F11)
    static int s_lastW = 0, s_lastH = 0;
    const bool resized = GetScreenWidth() != s_lastW || GetScreenHeight() != s_lastH;
    s_lastW = GetScreenWidth();
    s_lastH = GetScreenHeight();
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), resized ? ImGuiCond_Always : ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(520.0f, 0.0f), ImVec2(FLT_MAX, FLT_MAX));
    if (ImGui::Begin(ps2Tr("Settings (F1)###settings", "Configurações (F1)###settings"), &m_settingsVisible, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings))
    {
        {
            static const char *const s_langs[] = {"English", "Português"};
            int lang = g_ps2UiLang.load();
            ImGui::SetNextItemWidth(180.0f);
            if (ImGui::Combo("Language / Idioma", &lang, s_langs, IM_ARRAYSIZE(s_langs)))
                g_ps2UiLang = lang;
        }
        if (restartPending())
        {
            ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "%s", ps2Tr("Restart the game to apply the changes.", "Reinicie o jogo para aplicar as mudanças."));
            ImGui::SameLine();
            if (ImGui::Button(ps2Tr("Restart...", "Reiniciar...")))
                g_openRestart = true;
        }
        drawRestartPopups();
        if (ImGui::BeginTabBar("config-tabs"))
        {
            if (ImGui::BeginTabItem(ps2Tr("Video", "Vídeo")))
            {
                ImGui::SeparatorText(ps2Tr("Window", "Janela"));
                {
                    bool full = g_ps2Fullscreen.load();
                    if (ImGui::Checkbox(ps2Tr("Full screen (F11)", "Tela cheia (F11)"), &full))
                        g_ps2Fullscreen = full;
                }

                ImGui::SeparatorText(ps2Tr("Picture in the window", "Imagem na janela"));
                {
                    // indices do combo = kPs2Aspect4x3 / kPs2Aspect16x9 / kPs2AspectStretch
                    const char *const s_aspects[] = {ps2Tr("4:3 (as on a TV)", "4:3 (como numa TV)"), "16:9", ps2Tr("Stretch to fill the window", "Esticar para preencher a janela")};
                    int aspect = std::clamp(s.aspect.load(), 0, 2);
                    ImGui::SetNextItemWidth(260.0f);
                    if (ImGui::Combo("##aspecto", &aspect, s_aspects, IM_ARRAYSIZE(s_aspects)))
                        s.aspect = aspect;
                }
                bool linear = s.linearFilter.load();
                if (ImGui::Checkbox(ps2Tr("Smooth when enlarged (bilinear)", "Suavizar ao ampliar (bilinear)"), &linear))
                    s.linearFilter = linear;
                {
                    // The game's own cameras and menus in 16:9 (un5_overrides.cpp, un5_fps.cpppatch), from the next start on
                    bool wide = g_ps2WideNext.load();
                    if (ImGui::Checkbox(ps2Tr("Widescreen 16:9", "Widescreen 16:9 (tela larga)"), &wide))
                        askExperimental(0, wide ? 1 : 0);
                    ImGui::SameLine();
                    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "%s", ps2Tr("(EXPERIMENTAL)", "(EXPERIMENTAL)"));
                }
                bool showFps = g_ps2ShowFps.load();
                if (ImGui::Checkbox(ps2Tr("Show statistics (F3)", "Mostrar estatísticas (F3)"), &showFps))
                    g_ps2ShowFps = showFps;
                if (showFps && ImGui::TreeNode(ps2Tr("Statistics shown", "Itens das estatísticas")))
                {
                    // os grupos do PCSX2 (Interface > Exibicao na tela)
                    static const int kPerf[] = {kOsdSpeed, kOsdFps, kOsdVps, kOsdResolution, kOsdGsStats, kOsdCpu, kOsdGpu,
                                                kOsdIndicators, kOsdGpuDebug, kOsdGpuPipe, kOsdShaders};
                    static const int kSys[] = {kOsdHardware, kOsdVersion};
                    static const int kCfg[] = {kOsdSettings, kOsdFixes, kOsdInputs, kOsdTexReplace};
                    auto group = [](const char *title, const int *items, int n)
                    {
                        ImGui::TextDisabled("%s", title);
                        for (int i = 0; i < n; ++i)
                        {
                            bool v = g_ps2OsdItems[items[i]].load();
                            if (ImGui::Checkbox(ps2OsdItemLabel(items[i]), &v))
                                g_ps2OsdItems[items[i]] = v;
                        }
                    };
                    group(ps2Tr("Performance", "Desempenho"), kPerf, static_cast<int>(std::size(kPerf)));
                    group(ps2Tr("System", "Sistema"), kSys, static_cast<int>(std::size(kSys)));
                    group(ps2Tr("Settings and inputs", "Configurações e entradas"), kCfg, static_cast<int>(std::size(kCfg)));
                    ImGui::TreePop();
                }
                bool vsync = g_ps2HostVsync.load();
                if (ImGui::Checkbox("VSync", &vsync))
                    g_ps2HostVsync = vsync;
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("%s", ps2Tr("The window waits for the monitor to change the picture (no tearing).\n"
                                                  "At 120 fps on a 60 Hz monitor every other frame is shown.",
                                                  "A janela espera o monitor para trocar a imagem (sem rasgos na tela).\n"
                                                  "Com 120 fps num monitor de 60 Hz mostra 1 de cada 2 quadros do jogo."));
                bool matchRefresh = g_ps2MatchRefresh.load();
                if (ImGui::Checkbox(ps2Tr("Fullscreen: monitor in step with the game", "Tela cheia: monitor no ritmo do jogo"), &matchRefresh))
                    g_ps2MatchRefresh = matchRefresh;
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("%s", ps2Tr("In fullscreen the monitor goes to a refresh rate that is a multiple of the game's fps\n"
                                                  "(60 fps at 100 or 144 Hz stutters: some frames stay on screen longer than others).\n"
                                                  "The desktop's mode comes back when you leave fullscreen or the game.",
                                                  "Em tela cheia o monitor vai para uma taxa múltipla dos fps do jogo\n"
                                                  "(60 fps em 100 ou 144 Hz dá travadinhas: uns quadros ficam mais tempo na tela que outros).\n"
                                                  "O modo da área de trabalho volta ao sair da tela cheia ou do jogo."));

                ImGui::SeparatorText(ps2Tr("Internal resolution", "Resolução interna"));
                // como no PCSX2: multiplos da nativa, com o tamanho de um quadro de 512x448 e a classe de tela
                static char s_labels[kPs2MaxRenderScale][64];
                static const char *s_ptrs[kPs2MaxRenderScale] = {};
                if (!s_ptrs[0])
                    for (int i = 0; i < kPs2MaxRenderScale; ++i)
                    {
                        const int n = i + 1, h = 448 * n;
                        const char *cls = h >= 4320 ? "8K" : h >= 2880 ? "5K" : h >= 2160 ? "4K" : h >= 1440 ? "1440p QHD" : h >= 1080 ? "1080p Full HD" : "720p HD";
                        if (n == 1)
                            std::snprintf(s_labels[i], sizeof(s_labels[i]), "1x  (512x448)");
                        else
                            std::snprintf(s_labels[i], sizeof(s_labels[i]), "%dx  %dx%d  (~%s)", n, 512 * n, h, cls);
                        s_ptrs[i] = s_labels[i];
                    }
                int scale = std::clamp(s.renderScale.load(), 1, kPs2MaxRenderScale) - 1;
                ImGui::SetNextItemWidth(260.0f);
                if (ImGui::Combo("##escala", &scale, s_ptrs, kPs2MaxRenderScale))
                    s.renderScale = scale + 1;
                const int want = s.renderScale.load(), active = s.activeScale.load(), maxScale = s.maxScale.load();
                if (want > maxScale)
                    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), ps2Tr("this computer goes up to %dx (in use: %dx)", "neste computador vai até %dx (em uso: %dx)"), maxScale, active);
                else if (active != want)
                    ImGui::TextDisabled(ps2Tr("applied on the next frame... (in use: %dx)", "aplicando no próximo quadro... (em uso: %dx)"), active);

                // multiplica as distancias do overlay ADV (un5_fps.cpppatch): NPC 4000, bandidos 5000 (desenho e IA),
                // itens especiais/baus/caixas e barris 4000, armadilhas 3000
                ImGui::SeparatorText(ps2Tr("Draw distance (Master Mode)", "Distância de visão (modo história)"));
                {
                    int dist = g_ps2DrawDist.load();
                    ImGui::SetNextItemWidth(260.0f);
                    if (ImGui::SliderInt("##drawdist", &dist, 1, 10, "%dx", ImGuiSliderFlags_AlwaysClamp))
                        g_ps2DrawDist = dist;
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip(ps2Tr("People, bandits, items, chests, crates, barrels and traps. 1x = original.", "NPCs, bandidos, itens, baús, caixas, barris e armadilhas. 1x = original."));
                }

                const bool ntsc = ps2ForcedVideoMode() == 2u;
                if (ntsc)
                {
                    // so no NTSC (com o NTSCMode.pnach): o jogo em PAL fica nos 25 dele
                    ImGui::SeparatorText(ps2Tr("Frames per second", "Quadros por segundo"));
                    const int fps = s.fps.load();
                    int next = g_ps2FpsNext.load();
                    ImGui::RadioButton("30", &next, 30);
                    ImGui::SameLine();
                    ImGui::RadioButton("60", &next, 60);
                    ImGui::SameLine();
                    ImGui::RadioButton("120", &next, 120);
                    ImGui::SameLine();
                    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "(EXPERIMENTAL)");
                    if (next != g_ps2FpsNext)
                        askExperimental(1, next);
                    bool ujInterp = s.ujInterp.load();
                    if (ImGui::Checkbox(ps2Tr("Interpolated Ultimate Jutsu", "Ultimate Jutsu interpolado"), &ujInterp))
                        s.ujInterp = ujInterp;
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("%s", ps2Tr("On: Ultimate Jutsus run at the chosen rate, their animation (recorded at 25\n"
                                                      "frames) interpolated. Off: 25 fps. From the next one on.",
                                                      "Ligado: os Ultimate Jutsu rodam no ritmo escolhido, com a animação (gravada a 25\n"
                                                      "quadros) interpolada. Desligado: rodam a 25 fps. Vale no próximo."));
                    const int active = s.activeFps.load();
                    if (active == 25)
                        ImGui::TextDisabled(ps2Tr("Ultimate Jutsu: 25 fps, like its sound", "Ultimate Jutsu: 25 fps, como o áudio dele"));
                    else if (active > 0 && active != fps)
                        ImGui::TextDisabled(ps2Tr("now %d fps (movies keep their own rate)", "agora %d fps (filmes ficam no ritmo deles)"), active);
                }

                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem(ps2Tr("Game", "Jogo")))
            {
                // modulo PNACH_CHEATS (tools/overlays/un5_cheats.cpppatch) + un5_overrides.cpp, nos dois modos de video
                ImGui::SeparatorText(ps2Tr("Memory card", "Memory card"));
                drawCard100();
                ImGui::SeparatorText(ps2Tr("Fight", "Luta"));
                bool noExtraHit = g_ps2NoExtraHit.load();
                if (ImGui::Checkbox(ps2Tr("No Extra Hit", "Sem Extra Hit"), &noExtraHit))
                    g_ps2NoExtraHit = noExtraHit;
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip(ps2Tr("The blow that would open the Extra Hit is a normal one.", "O golpe que abriria o Extra Hit vira um golpe normal."));
                bool noJankenpon = g_ps2NoJankenpon.load();
                if (ImGui::Checkbox(ps2Tr("No Jan Ken Pon", "Sem JanKenPon"), &noJankenpon))
                    g_ps2NoJankenpon = noJankenpon;
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip(ps2Tr("Clashing blows do not open the Jan Ken Pon.", "O choque de golpes não abre o JanKenPon."));
                bool noSupport = g_ps2NoSupport.load();
                if (ImGui::Checkbox(ps2Tr("No support character", "Sem suporte"), &noSupport))
                    g_ps2NoSupport = noSupport;
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip(ps2Tr("Support (linked) characters are off in the character select.", "Personagens de suporte desligados na seleção."));
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem(ps2Tr("HD textures", "Texturas HD")))
            {
                // pacotes do PCSX2 (gs_texreplace.cpp): mesmos nomes de arquivo, mesma pasta textures/<serial>/
                Ps2TexReplaceSettings &tr = ps2TexReplaceSettings();
                ImGui::SeparatorText(ps2Tr("HD textures (PCSX2 packs)", "Texturas HD (pacotes do PCSX2)"));
                bool replace = tr.replace.load();
                if (ImGui::Checkbox(ps2Tr("Use HD textures", "Usar texturas HD"), &replace))
                {
                    tr.replace = replace;
                    ++tr.gen;
                }
                bool dump = tr.dump.load();
                if (ImGui::Checkbox(ps2Tr("Dump the original textures", "Gravar texturas originais (dump)"), &dump))
                {
                    tr.dump = dump;
                    ++tr.gen;
                }
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("%s", ps2Tr("Writes every new texture to dumps/ with the name PCSX2 would give it: edit it and\n"
                                                  "put it in replacements/. The game is slower while this is on.",
                                                  "Grava cada textura nova em dumps/ com o nome que o PCSX2 usaria: é só editar e\n"
                                                  "colocar em replacements/. Deixa o jogo mais lento enquanto estiver ligado."));
                const std::string dir = ps2texrep::packDir();
                ImGui::TextWrapped(ps2Tr("Folder: %s", "Pasta: %s"), dir.c_str());
                ImGui::Text(ps2Tr("Serial: %s   |   %zu textures in the pack", "Serial: %s   |   %zu texturas no pacote"), ps2texrep::serial().c_str(), ps2texrep::indexedCount());
                ImGui::Text(ps2Tr("Replaced: %llu   |   dumped: %llu", "Substituídas: %llu   |   gravadas: %llu"), static_cast<unsigned long long>(ps2texrep::replacedCount()),
                            static_cast<unsigned long long>(ps2texrep::dumpedCount()));
                if (ImGui::Button(ps2Tr("Read the folder again", "Reler pasta")))
                    ps2texrep::rescan();
                ImGui::SameLine();
                if (ImGui::Button(ps2Tr("Open the folder", "Abrir pasta")))
                    OpenURL(dir.c_str());
                ImGui::TextDisabled("%s", ps2Tr("Copy the pack (PCSX2's replacements folder) into the folder above.\n"
                                                "PNG and DDS (uncompressed or BC1-BC3); subfolders are read too.",
                                                "Copie o conteúdo do pacote (a pasta replacements do PCSX2) para dentro da pasta acima.\n"
                                                "PNG e DDS (sem compressão ou BC1-BC3); subpastas valem."));
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem(ps2Tr("Controls", "Controles")))
            {
                drawControlsTab();
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
        // grava sozinho quando algo muda (sem esperar o botao do mouse ser solto num slider)
        if (!ImGui::IsAnyItemActive())
        {
            if (const char *saved = ps2VideoSettingsAutoSave())
                m_settingsSaved = saved;
        }
        ImGui::Separator();
        if (m_settingsSaved && !*m_settingsSaved)
            ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), ps2Tr("could not write the settings file", "não consegui gravar o arquivo de configurações"));
        ImGui::TextDisabled(ps2Tr("F1 closes   |   F11 full screen   |   F3 statistics", "F1 fecha   |   F11 tela cheia   |   F3 estatísticas"));
    }
    ImGui::End();
#endif
}

void PS2DebugPanel::draw(PS2Runtime &runtime)
{
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
    if (!m_initialized)
    {
        return;
    }

    // F1: configuracoes; F2: Runtime Debugger
    if (IsKeyPressed(KEY_F1))
    {
        m_settingsVisible = !m_settingsVisible;
        m_settingsSaved = nullptr;
    }
    if (IsKeyPressed(KEY_F2))
    {
        toggleVisible();
    }

    if (!m_visible && !m_settingsVisible)
    {
        return;
    }

    rlImGuiBegin();

    if (m_settingsVisible)
        drawSettings();

    if (!m_visible)
    {
        rlImGuiEnd();
        return;
    }

    ImGui::SetNextWindowSize(ImVec2(780.0f, 620.0f), ImGuiCond_FirstUseEver);
    if (ImGui::Begin(ps2Tr("Runtime Debugger (F2)###debugger", "Depurador (F2)###debugger"), &m_visible, ImGuiWindowFlags_MenuBar))
    {
        if (ImGui::BeginMenuBar())
        {
            ImGui::MenuItem(ps2Tr("Registers", "Registradores"), nullptr, &m_showRegisters);
            ImGui::EndMenuBar();
        }

        if (ImGui::BeginTabBar("debug-tabs"))
        {
            if (ImGui::BeginTabItem("CPU"))
            {
                drawCpuTab(runtime, m_showRegisters);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Threads"))
            {
                drawThreadsTab(runtime);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Kernel"))
            {
                drawKernelTab(runtime);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("IOP/SIF"))
            {
                drawIopTab(runtime);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem(ps2Tr("RPC History", "Histórico RPC")))
            {
                drawRpcHistoryTab(runtime);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("PAD"))
            {
                drawPadTab();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem(ps2Tr("File/CD", "Arquivos/CD")))
            {
                drawFileCdTab(runtime);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("GS"))
            {
                drawGsTab(runtime);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("DMA/IO"))
            {
                drawIoTab(runtime);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem(ps2Tr("Logs", "Registro")))
            {
                drawLogsTab();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem(ps2Tr("Memory", "Memória")))
            {
                uint32_t bytes = m_memoryBytes;
                ImGui::InputScalar(ps2Tr("Address", "Endereço"), ImGuiDataType_U32, &m_memoryAddress, nullptr, nullptr, "%08X", ImGuiInputTextFlags_CharsHexadecimal);
                ImGui::InputScalar("Bytes", ImGuiDataType_U32, &bytes, nullptr, nullptr, "%u");
                m_memoryBytes = std::clamp<unsigned int>(bytes, 16u, 0x1000u);
                ImGui::SameLine();
                if (ImGui::Button("PC"))
                    m_memoryAddress = runtime.m_debugPc.load(std::memory_order_relaxed);
                ImGui::SameLine();
                if (ImGui::Button("SP"))
                    m_memoryAddress = runtime.m_debugSp.load(std::memory_order_relaxed);
                ImGui::SameLine();
                if (ImGui::Button("GP"))
                    m_memoryAddress = runtime.m_debugGp.load(std::memory_order_relaxed);
                ImGui::Separator();
                drawHexDump(runtime.memory().getRDRAM(), m_memoryAddress, m_memoryBytes);
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
    }
    ImGui::End();

    rlImGuiEnd();
#else
    (void)runtime;
#endif
}
