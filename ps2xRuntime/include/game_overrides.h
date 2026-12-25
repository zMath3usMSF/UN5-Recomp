#ifndef PS2_GAME_OVERRIDES_H
#define PS2_GAME_OVERRIDES_H

#include <cstdint>
#include <string>
#include <string_view>

class PS2Runtime;
struct R5900Context;

namespace ps2_game_overrides
{
    using ApplyFn = void (*)(PS2Runtime &runtime);

    struct Descriptor
    {
        const char *name = "";
        const char *elfName = "";
        uint32_t entry = 0;
        uint32_t crc32 = 0;
        ApplyFn apply = nullptr;
    };

    class AutoRegister
    {
    public:
        explicit AutoRegister(const Descriptor &descriptor);
    };

    void registerDescriptor(const Descriptor &descriptor);
    void applyMatching(PS2Runtime &runtime, const std::string &elfPath, uint32_t entry, uint32_t crc32, bool crc32Valid);

    // Runtime helper for game-specific modules:
    // bind an address to an existing syscall/stub handler by name.
    bool bindAddressHandler(PS2Runtime &runtime, uint32_t address, std::string_view handlerName);

    // Escritas de um .pnach (tools/overlays/build_pnach.py): 1, 2 ou 4 bytes na RAM do EE. Aplicadas na hora (antes
    // do jogo comecar) e a cada vsync, como o patch=1 do PCSX2 (once: so na hora, como o patch=0). ovlBase != 0: o
    // endereco e de um overlay (cabecalho 'MWo3' nessa base) e so vale com ele carregado e cobrindo o endereco.
    struct PnachWrite
    {
        uint32_t addr;
        uint32_t value;
        uint8_t size;
        bool once;
        uint32_t ovlBase;
    };
    void addPnachWrites(PS2Runtime &runtime, const PnachWrite *writes, size_t count, const char *name);
    // EeScheduler, a cada VBlankStart.
    void applyPnachWrites(uint8_t *rdram);

    // Troca a funcao de um endereco na tabela de um overlay (nome como em PS2OverlayTable, ex. "BTL"); false se o
    // overlay ou o endereco nao existem. Antes do jogo rodar (override do jogo).
    using RecompiledFn = void (*)(uint8_t *, R5900Context *, PS2Runtime *);
    bool replaceOverlayFunction(const char *overlayName, uint32_t address, RecompiledFn fn);
    // The function in that table now (nullptr = no such overlay or address), for a hook to call.
    RecompiledFn lookupOverlayFunction(const char *overlayName, uint32_t address);

    // Funcao chamada pelo EeScheduler em cada VBlankStart, na thread do jogo (modulos do jogo: ritmo, patches).
    using VsyncHook = void (*)(PS2Runtime &runtime, uint8_t *rdram, uint64_t vsyncTick);
    void addVsyncHook(VsyncHook hook);
    void runVsyncHooks(PS2Runtime &runtime, uint8_t *rdram, uint64_t vsyncTick);
}

#define PS2_GAME_OVERRIDE_JOIN2(a, b) a##b
#define PS2_GAME_OVERRIDE_JOIN(a, b) PS2_GAME_OVERRIDE_JOIN2(a, b)

#define PS2_REGISTER_GAME_OVERRIDE(NAME_LITERAL, ELF_NAME_LITERAL, ENTRY_U32, CRC32_U32, APPLY_FN)      \
    namespace                                                                                             \
    {                                                                                                     \
        static const ps2_game_overrides::Descriptor PS2_GAME_OVERRIDE_JOIN(kPs2OverrideDesc_, __LINE__) \
        {                                                                                                 \
            NAME_LITERAL,                                                                                 \
            ELF_NAME_LITERAL,                                                                             \
            static_cast<uint32_t>(ENTRY_U32),                                                             \
            static_cast<uint32_t>(CRC32_U32),                                                             \
            APPLY_FN                                                                                      \
        };                                                                                                \
        static const ps2_game_overrides::AutoRegister PS2_GAME_OVERRIDE_JOIN(kPs2OverrideReg_, __LINE__)\
            (PS2_GAME_OVERRIDE_JOIN(kPs2OverrideDesc_, __LINE__));                                       \
    }

#endif // PS2_GAME_OVERRIDES_H
