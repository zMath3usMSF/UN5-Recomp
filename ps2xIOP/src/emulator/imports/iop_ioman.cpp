#include "iop_ioman.h"

#include "../core/iop_cpu.h"
#include "../core/iop_memory.h"
#include "../iop_trace.h"
#include "../services/iop_rpc.h"

#include "ps2x/iop/iop_host.h"

#include <algorithm>
#include <cstdio>

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr int32_t kEnoent = -2;
        constexpr int32_t kEbadf = -9;
        constexpr int32_t kEinval = -22;
        constexpr int32_t kEacces = -13;
        // Flags do ioman do PS2: O_RDONLY=1, O_WRONLY=2, O_RDWR=3 (bit 1 = escrita), O_CREAT=0x200.
        constexpr uint32_t kOpenWriteBit = 0x0002u;
        constexpr uint32_t kOpenCreate = 0x0200u;
    }

    IopIoman::IopIoman(IopHost &host, IopMemory &memory) noexcept
        : m_host(host),
          m_memory(memory)
    {
    }

    void IopIoman::reset()
    {
        m_devices.clear();
        closeAll();
        m_nextFd = 3;
        m_openLogCount = 0u;
    }

    void IopIoman::closeAll()
    {
        for (auto &[fd, file] : m_files)
        {
            (void)fd;
            m_host.closeHostFile(file.handle);
        }
        m_files.clear();
    }

    bool IopIoman::dispatchImport(uint16_t ordinal, IopCpuState &cpu, IopGuestExecutor &executor)
    {
        constexpr size_t kMaxDevices = 16u;
        const uint32_t a0 = cpu.gpr[4];
        const auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };

        // open/close/read/lseek: sem eles o import caia no "nao tratado" e devolvia 0, entao o
        // read do SNDBASE.IRX (bancos de som da luta, cdrom0:\DATA\SNDDATA.BIN) lia 0 bytes e
        // ficava em loop imprimindo "file read error!".
        switch (ordinal)
        {
        case 4: // open(name, flags, mode)
        {
            const std::string name = m_memory.readString(a0, 256u);
            IopTrace::get().onOpen(name.c_str());
            const uint32_t flags = cpu.gpr[5];
            if ((flags & (kOpenWriteBit | kOpenCreate)) != 0u)
            {
                if (m_openLogCount < 32u)
                {
                    ++m_openLogCount;
                    std::fprintf(stderr, "[IOP ioman] open '%s' recusado (escrita, flags=0x%x)\n", name.c_str(), flags);
                }
                setV0(static_cast<uint32_t>(kEacces));
                return true;
            }
            const std::string hostPath = m_host.translateGuestPath(name);
            const uint64_t handle = hostPath.empty() ? 0u : m_host.openHostFile(hostPath);
            uint64_t size = 0u;
            if (handle == 0u || !m_host.hostFileSize(handle, size))
            {
                if (handle != 0u)
                    m_host.closeHostFile(handle);
                if (m_openLogCount < 32u)
                {
                    ++m_openLogCount;
                    std::fprintf(stderr, "[IOP ioman] open '%s' falhou (host='%s')\n", name.c_str(), hostPath.c_str());
                }
                setV0(static_cast<uint32_t>(kEnoent));
                return true;
            }
            const int32_t fd = m_nextFd++;
            m_files[fd] = OpenFile{handle, size, 0u};
            if (m_openLogCount < 32u)
            {
                ++m_openLogCount;
                std::fprintf(stderr, "[IOP ioman] open '%s' -> fd %d (%llu bytes)\n",
                             name.c_str(), fd, static_cast<unsigned long long>(size));
            }
            setV0(static_cast<uint32_t>(fd));
            return true;
        }
        case 5: // close(fd)
        {
            const auto it = m_files.find(static_cast<int32_t>(a0));
            if (it == m_files.end())
            {
                setV0(static_cast<uint32_t>(kEbadf));
                return true;
            }
            m_host.closeHostFile(it->second.handle);
            m_files.erase(it);
            // O wrapper de close do SNDBASE.IRX compara o retorno com o fd e repete
            // ("file close error!") se for diferente, entao devolve o proprio fd.
            setV0(a0);
            return true;
        }
        case 6: // read(fd, buffer, size)
        {
            const auto it = m_files.find(static_cast<int32_t>(a0));
            if (it == m_files.end())
            {
                setV0(static_cast<uint32_t>(kEbadf));
                return true;
            }
            OpenFile &file = it->second;
            IopTrace::get().line("ioman read fd=%d posicao=0x%llx", static_cast<int>(a0), static_cast<unsigned long long>(file.position));
            const uint32_t buffer = cpu.gpr[5];
            const int32_t requested = static_cast<int32_t>(cpu.gpr[6]);
            if (requested < 0)
            {
                setV0(static_cast<uint32_t>(kEinval));
                return true;
            }
            const uint64_t remaining = file.position < file.size ? file.size - file.position : 0u;
            const size_t wanted = static_cast<size_t>(std::min<uint64_t>(remaining, static_cast<uint64_t>(requested)));
            std::vector<uint8_t> bytes(wanted);
            size_t got = 0u;
            if (wanted != 0u &&
                (!m_host.readHostFile(file.handle, file.position, bytes.data(), wanted, got) ||
                 !m_memory.writeRam(buffer, bytes.data(), got)))
            {
                setV0(static_cast<uint32_t>(kEinval));
                return true;
            }
            file.position += got;
            setV0(static_cast<uint32_t>(got));
            return true;
        }
        case 8: // lseek(fd, offset, whence)
        {
            const auto it = m_files.find(static_cast<int32_t>(a0));
            if (it == m_files.end())
            {
                setV0(static_cast<uint32_t>(kEbadf));
                return true;
            }
            OpenFile &file = it->second;
            const int64_t offset = static_cast<int32_t>(cpu.gpr[5]);
            int64_t base = 0;
            switch (cpu.gpr[6])
            {
            case 0u: base = 0; break;
            case 1u: base = static_cast<int64_t>(file.position); break;
            case 2u: base = static_cast<int64_t>(file.size); break;
            default:
                setV0(static_cast<uint32_t>(kEinval));
                return true;
            }
            const int64_t target = base + offset;
            if (target < 0 || target > 0x7FFFFFFF)
            {
                setV0(static_cast<uint32_t>(kEinval));
                return true;
            }
            file.position = static_cast<uint64_t>(target);
            setV0(static_cast<uint32_t>(target));
            return true;
        }
        case 20: // AddDrv
        {
            if (a0 == 0u || m_devices.size() >= kMaxDevices)
            {
                setV0(0xFFFFFFFFu);
                return true;
            }

            const uint32_t nameAddress = m_memory.read32(a0);
            const uint32_t operations = m_memory.read32(a0 + 16u);
            const std::string name = m_memory.readString(nameAddress, 64u);
            if (nameAddress == 0u || operations == 0u || name.empty())
            {
                setV0(0xFFFFFFFFu);
                return true;
            }

            m_devices.push_back({a0, cpu.gpr[28], name});
            const uint32_t init = m_memory.read32(operations);
            if (init != 0u)
            {
                const int32_t result = static_cast<int32_t>(
                    executor.executeGuestFunction(init, a0, 0u, 0u, 0u, cpu.gpr[28]));
                if (result < 0)
                {
                    m_devices.pop_back();
                    setV0(0xFFFFFFFFu);
                    return true;
                }
            }

            setV0(0u);
            return true;
        }
        case 21: // DelDrv
        {
            const std::string name = m_memory.readString(a0, 64u);
            const auto device = std::find_if(
                m_devices.begin(), m_devices.end(),
                [&](const Device &candidate)
                { return candidate.name == name; });
            if (device == m_devices.end())
            {
                setV0(0xFFFFFFFFu);
                return true;
            }

            const uint32_t operations = m_memory.read32(device->address + 16u);
            const uint32_t deinit = operations != 0u ? m_memory.read32(operations + 4u) : 0u;
            if (deinit != 0u)
                (void)executor.executeGuestFunction(deinit, device->address, 0u, 0u, 0u, device->gp);
            m_devices.erase(device);
            setV0(0u);
            return true;
        }
        default:
            return false;
        }
    }
}
