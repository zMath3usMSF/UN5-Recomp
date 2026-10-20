#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace ps2x::iop
{
    class IopHost;
}

namespace ps2x::iop::detail
{
    struct IopCpuState;
    class IopGuestExecutor;
    class IopMemory;

    class IopIoman
    {
    public:
        IopIoman(IopHost &host, IopMemory &memory) noexcept;

        void reset();
        [[nodiscard]] bool dispatchImport(uint16_t ordinal, IopCpuState &cpu, IopGuestExecutor &executor);

    private:
        struct Device
        {
            uint32_t address = 0u;
            uint32_t gp = 0u;
            std::string name;
        };

        // Arquivo aberto por open() (somente leitura, ex.: cdrom0:\DATA\SNDDATA.BIN;1 do SNDBASE).
        struct OpenFile
        {
            uint64_t handle = 0u;
            uint64_t size = 0u;
            uint64_t position = 0u;
        };

        void closeAll();

        IopHost &m_host;
        IopMemory &m_memory;
        std::vector<Device> m_devices;
        std::unordered_map<int32_t, OpenFile> m_files;
        int32_t m_nextFd = 3;
        uint32_t m_openLogCount = 0u;
    };
}
