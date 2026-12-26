#include "game_overrides.h"
#include "ps2_runtime.h"
#include "ps2_runtime_calls.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "ps2_log.h"
#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <optional>
#include <vector>

namespace
{
    struct PnachSet
    {
        const ps2_game_overrides::PnachWrite *writes;
        size_t count;
        const char *name;
    };
    std::vector<PnachSet> &pnachSets()
    {
        static std::vector<PnachSet> sets;
        return sets;
    }

    // Overlay do CodeWarrior carregado em base: 'MWo3', id, base, texto, dados, bss. Devolve o fim (0 = nao esta la).
    uint32_t loadedOverlayEnd(const uint8_t *rdram, uint32_t base)
    {
        if (base + 24u > PS2_RAM_SIZE)
            return 0u;
        uint32_t h[6];
        std::memcpy(h, rdram + base, sizeof(h));
        if (h[0] != 0x336F574Du || h[2] != base)
            return 0u;
        return base + h[3] + h[4] + h[5];
    }

    void applyPnachSet(uint8_t *rdram, const PnachSet &set, bool first)
    {
        uint32_t lastBase = ~0u, lastEnd = 0u;
        for (size_t i = 0; i < set.count; ++i)
        {
            const ps2_game_overrides::PnachWrite &w = set.writes[i];
            if (w.once && !first)
                continue;
            const uint32_t addr = w.addr & 0x01FFFFFFu;
            if (addr + w.size > PS2_RAM_SIZE)
                continue;
            if (w.ovlBase != 0u)
            {
                if (w.ovlBase != lastBase)
                {
                    lastBase = w.ovlBase;
                    lastEnd = loadedOverlayEnd(rdram, w.ovlBase);
                }
                if (w.addr >= lastEnd)
                    continue;
            }
            // Little-endian, as the EE. Fixed sizes: thousands of these every vsync, each one was a call to memcpy.
            if (w.size == 4u)
                std::memcpy(rdram + addr, &w.value, 4);
            else if (w.size == 2u)
                std::memcpy(rdram + addr, &w.value, 2);
            else
                std::memcpy(rdram + addr, &w.value, w.size);
        }
    }

    std::mutex &registryMutex()
    {
        static std::mutex mutex;
        return mutex;
    }

    std::vector<ps2_game_overrides::Descriptor> &descriptorRegistry()
    {
        static std::vector<ps2_game_overrides::Descriptor> registry;
        return registry;
    }

    bool equalsIgnoreCaseAscii(std::string_view lhs, std::string_view rhs)
    {
        if (lhs.size() != rhs.size())
        {
            return false;
        }

        for (size_t i = 0; i < lhs.size(); ++i)
        {
            const auto l = static_cast<unsigned char>(lhs[i]);
            const auto r = static_cast<unsigned char>(rhs[i]);
            if (std::tolower(l) != std::tolower(r))
            {
                return false;
            }
        }

        return true;
    }

    std::string basenameFromPath(const std::string &path)
    {
        std::error_code ec;
        const std::filesystem::path fsPath(path);
        const std::filesystem::path leaf = fsPath.filename();
        if (leaf.empty())
        {
            return path;
        }
        return leaf.string();
    }

    // Mesmo formato dos wrappers gerados (ex. FUN_0015e930_0x15e930): o pc volta para o ra antes do
    // handler. O handler cru deixava o pc no endereco da funcao; se a thread era preemptada no checkpoint do
    // JAL (dispatchGuestBranch), o escalonador retomava nesse pc e chamava o handler de novo para sempre
    // (UN5: thread 6 presa em scePadRead, jogo a 0 fps).
    template <PS2Runtime::RecompiledFunction Handler>
    void returnToCallerHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        ctx->pc = getRegU32(ctx, 31);
        Handler(rdram, ctx, runtime);
    }

    std::optional<PS2Runtime::RecompiledFunction> resolveHandlerByName(std::string_view handlerName)
    {
        const std::string_view resolvedSyscall = ps2_runtime_calls::resolveSyscallName(handlerName);
        if (!resolvedSyscall.empty())
        {
#define PS2_RESOLVE_SYSCALL(name)                       \
    if (resolvedSyscall == std::string_view{#name})     \
    {                                                   \
        return &returnToCallerHandler<&ps2_syscalls::name>; \
    }
            PS2_SYSCALL_LIST(PS2_RESOLVE_SYSCALL)
#undef PS2_RESOLVE_SYSCALL
        }

        const std::string_view resolvedStub = ps2_runtime_calls::resolveStubName(handlerName);
        if (!resolvedStub.empty())
        {
#define PS2_RESOLVE_STUB(name)                           \
    if (resolvedStub == std::string_view{#name})         \
    {                                                    \
        return &returnToCallerHandler<&ps2_stubs::name>; \
    }
            PS2_STUB_LIST(PS2_RESOLVE_STUB)
#undef PS2_RESOLVE_STUB
        }

        return std::nullopt;
    }
}
namespace ps2_game_overrides
{
    AutoRegister::AutoRegister(const Descriptor &descriptor)
    {
        registerDescriptor(descriptor);
    }

    void registerDescriptor(const Descriptor &descriptor)
    {
        if (!descriptor.apply)
        {
            std::cerr << "[game_overrides] ignoring descriptor with null apply callback." << std::endl;
            return;
        }

        std::lock_guard<std::mutex> lock(registryMutex());
        descriptorRegistry().push_back(descriptor);
    }

    bool bindAddressHandler(PS2Runtime &runtime, uint32_t address, std::string_view handlerName)
    {
        const auto resolved = resolveHandlerByName(handlerName);
        if (!resolved.has_value())
        {
            std::cerr << "[game_overrides] unresolved handler '" << handlerName
                      << "' for address 0x" << std::hex << address << std::dec << std::endl;
            return false;
        }

        return runtime.replaceFunction(address, resolved.value());
    }

    void applyMatching(PS2Runtime &runtime,
                       const std::string &elfPath,
                       uint32_t entry,
                       uint32_t fileCrc32,
                       bool fileCrcValid)
    {

        std::vector<Descriptor> descriptors;
        {
            std::lock_guard<std::mutex> lock(registryMutex());
            descriptors = descriptorRegistry();
        }

        if (descriptors.empty())
        {
            return;
        }

        const std::string elfName = basenameFromPath(elfPath);
        size_t appliedCount = 0;
        for (const Descriptor &descriptor : descriptors)
        {
            if (!descriptor.apply)
            {
                continue;
            }

            if (descriptor.elfName && descriptor.elfName[0] != '\0')
            {
                if (!equalsIgnoreCaseAscii(descriptor.elfName, elfName))
                {
                    continue;
                }
            }

            if (descriptor.entry != 0u && descriptor.entry != entry)
            {
                continue;
            }

            if (descriptor.crc32 != 0u)
            {
                if (!fileCrcValid || fileCrc32 != descriptor.crc32)
                {
                    continue;
                }
            }

            const char *name = (descriptor.name && descriptor.name[0] != '\0')
                                   ? descriptor.name
                                   : "unnamed";
            RUNTIME_LOG("[game_overrides] applying '" << name << "'");
            descriptor.apply(runtime);
            ++appliedCount;
        }

        if (appliedCount > 0)
        {
            RUNTIME_LOG("[game_overrides] applied " << appliedCount << " matching override(s).");
        }
    }
}

void ps2_game_overrides::addPnachWrites(PS2Runtime &runtime, const PnachWrite *writes, size_t count, const char *name)
{
    if (!writes || count == 0u)
        return;
    const PnachSet set{writes, count, name ? name : "pnach"};
    pnachSets().push_back(set);
    applyPnachSet(runtime.memory().getRDRAM(), set, true);
}

void ps2_game_overrides::applyPnachWrites(uint8_t *rdram)
{
    if (!rdram)
        return;
    for (const PnachSet &set : pnachSets())
        applyPnachSet(rdram, set, false);
}

namespace
{
    std::vector<ps2_game_overrides::VsyncHook> &vsyncHooks()
    {
        static std::vector<ps2_game_overrides::VsyncHook> hooks;
        return hooks;
    }
}

void ps2_game_overrides::addVsyncHook(VsyncHook hook)
{
    if (hook)
        vsyncHooks().push_back(hook);
}

void ps2_game_overrides::runVsyncHooks(PS2Runtime &runtime, uint8_t *rdram, uint64_t vsyncTick)
{
    for (VsyncHook hook : vsyncHooks())
        hook(runtime, rdram, vsyncTick);
}
