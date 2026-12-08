#include "ps2x/iop/iop_subsystem.h"

#include "iop_service.h"
#include "iop_module_manager.h"
#include "emulator/iop_emulator.h"
#include "emulator/services/iop_module_loader.h"
#include "module_factories.h"
#include "ps2x/iop/ps2_path.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

// So a thread do EE: ciclos ainda nao repassados a thread do IOP (evita um atomico por checkpoint). Globais para o
// EeScheduler::accountCycles acumular sem chamada enquanto nao chega ao limite (0 = sem thread: sempre chama).
uint64_t g_ps2IopLocalEe = 0u;
uint64_t g_ps2IopLocalEeLimit = 0u;
static std::atomic<int> g_ps2IopLockWaiters{0}; // threads esperando o mutex do emulador

namespace ps2x::iop
{
    namespace
    {
        bool iopThreadRequested()
        {
            static const bool s_on = []
            {
                const char *e = std::getenv("PS2_IOP_THREAD");
                const bool on = !(e && e[0] == '0'); // ligado por padrao desde 2026-11-16
                std::fprintf(stderr, "[IOP] %s\n", on ? "thread propria (PS2_IOP_THREAD=0 volta para a thread do EE)" : "na thread do EE");
                return on;
            }();
            return s_on;
        }
    }

    class IopSubsystem::Impl
    {
    public:
        explicit Impl(IopHost &hostRef)
            : host(hostRef),
              emulator(hostRef)
        {
            coreServices.emplace_back(detail::createMcservService(host));
            coreServices.emplace_back(detail::createDbcmanService(host));
            coreServices.emplace_back(detail::createLibSdService(host));
            refreshServiceModuleKeys();
            rebuildRoutes();
        }

        bool serviceActive(const detail::IopService &service) const
        {
            return moduleManager.isLoaded(service.moduleAliases());
        }

        void refreshServiceModuleKeys()
        {
            std::vector<std::string> keys;
            for (const auto &service : coreServices)
            {
                for (std::string_view alias : service->moduleAliases())
                    keys.emplace_back(alias);
            }
            moduleManager.setServiceModuleKeys(std::move(keys));
        }

        void rebuildRoutes()
        {
            routes.clear();
            lastError.clear();
            for (const auto &service : coreServices)
            {
                if (!serviceActive(*service))
                    continue;
                for (const uint32_t sid : service->sids())
                {
                    if (!routes.emplace(sid, service.get()).second)
                    {
                        std::ostringstream out;
                        out << "duplicate IOP SID 0x" << std::hex << sid << " in core services";
                        lastError = out.str();
                        routes.clear();
                        return;
                    }
                }
            }
        }

        void recordLoadOutcome(std::string_view path, bool hle)
        {
            constexpr size_t maxOutcomes = 32u;
            if (loadOutcomes.size() >= maxOutcomes || !loggedLoadPaths.emplace(path).second)
                return;
            std::string message = hle ? "[IOP:HLE] fallback module='" : "[IOP:load-failed] module='";
            message.append(path);
            message += hle ? "' physical IRX unavailable; using registered HLE provider"
                           : "' no HLE provider accepted the module; physical IRX was not loaded";
            loadOutcomes.push_back(message);
            host.log(hle ? LogLevel::Info : LogLevel::Warning, message);
        }

        IopHost &host;
        detail::ServiceList coreServices;
        std::unordered_map<uint32_t, detail::IopService *> routes;
        std::vector<std::string> loadOutcomes;
        std::unordered_set<std::string> loggedLoadPaths;
        std::string lastError;
        detail::IopModuleManager moduleManager;
        detail::IopEmulator emulator;

        // O IOP roda numa thread propria (PS2_IOP_THREAD=0 desliga). O EE so soma os ciclos (orcamento) e a thread os consome em
        // pedacos, entao o IOP nunca passa do EE. Tudo que mexe no emulador pega o mutex (recursivo: o codigo do IOP chama
        // o host, que volta em readMemory/writeMemory). O RPC do EE alcanca o IOP antes (roda o pendente) como no modo antigo.
        static bool threadRequested() { return iopThreadRequested(); }
        static constexpr uint64_t kWakeEeCycles = 1u << 16;  // acorda a thread a cada ~0.2 ms de tempo do EE
        static constexpr uint64_t kChunkEeCycles = 1u << 14; // pedaco por posse do mutex (~2k ciclos do IOP)
        mutable std::recursive_mutex mutex;
        std::mutex wakeMutex;
        std::condition_variable wakeCv;
        std::atomic<uint64_t> pendingEe{0};
        std::atomic<bool> sleeping{false};
        std::atomic<bool> stopping{false};
        std::thread worker;
        const bool threaded = iopThreadRequested();
        static constexpr uint64_t kPublishEeCycles = 4096u;

        void runPendingLocked()
        {
            uint64_t take = pendingEe.exchange(0u, std::memory_order_acq_rel);
            if (take)
                emulator.runEeCycles(take);
        }

        void workerLoop()
        {
            while (!stopping.load(std::memory_order_acquire))
            {
                if (pendingEe.load(std::memory_order_acquire) < kWakeEeCycles)
                {
                    std::unique_lock<std::mutex> lock(wakeMutex);
                    sleeping.store(true, std::memory_order_release);
                    wakeCv.wait_for(lock, std::chrono::milliseconds(2), [&]
                                    { return stopping.load(std::memory_order_acquire) || pendingEe.load(std::memory_order_acquire) >= kWakeEeCycles; });
                    sleeping.store(false, std::memory_order_release);
                }
                uint64_t take = pendingEe.exchange(0u, std::memory_order_acq_rel);
                while (take && !stopping.load(std::memory_order_relaxed))
                {
                    const uint64_t chunk = take < kChunkEeCycles ? take : kChunkEeCycles;
                    {
                        std::lock_guard<std::recursive_mutex> lock(mutex);
                        emulator.runEeCycles(chunk);
                    }
                    // quem espera o mutex (o EE num SIF/RPC) passa na frente: o mutex nao e justo e esta thread o
                    // retomava em seguida, deixando o EE parado por varios pedacos (~2,5% da GameThread na luta)
                    for (int spin = 0; g_ps2IopLockWaiters.load(std::memory_order_acquire) != 0 && spin < 4096; ++spin)
                        std::this_thread::yield();
                    take -= chunk;
                }
            }
        }

        void addEeCycles(uint64_t eeCycles)
        {
            if (!worker.joinable())
                worker = std::thread([this] { workerLoop(); });
            const uint64_t now = pendingEe.fetch_add(eeCycles, std::memory_order_acq_rel) + eeCycles;
            if (now >= kWakeEeCycles && now - eeCycles < kWakeEeCycles && sleeping.load(std::memory_order_acquire))
                wakeCv.notify_one();
        }

        void stopWorker()
        {
            if (!worker.joinable())
                return;
            stopping.store(true, std::memory_order_release);
            wakeCv.notify_one();
            worker.join();
            stopping.store(false, std::memory_order_release);
        }

        ~Impl() { stopWorker(); }
    };

    namespace
    {
        // trava o emulador so no modo com thread (no modo antigo tudo ja roda na thread do EE)
        struct IopLock
        {
            std::unique_lock<std::recursive_mutex> lock;
            explicit IopLock(std::recursive_mutex &m)
                : lock(m, std::defer_lock)
            {
                if (iopThreadRequested() && !lock.try_lock())
                {
                    g_ps2IopLockWaiters.fetch_add(1, std::memory_order_acq_rel);
                    lock.lock();
                    g_ps2IopLockWaiters.fetch_sub(1, std::memory_order_acq_rel);
                }
            }
        };
    }

    IopSubsystem::IopSubsystem(IopHost &host)
        : m_impl(std::make_unique<Impl>(host))
    {
        g_ps2IopLocalEe = 0u;
        g_ps2IopLocalEeLimit = m_impl->threaded ? Impl::kPublishEeCycles : 0u;
    }

    IopSubsystem::~IopSubsystem() = default;
    IopSubsystem::IopSubsystem(IopSubsystem &&) noexcept = default;
    IopSubsystem &IopSubsystem::operator=(IopSubsystem &&) noexcept = default;

    void IopSubsystem::reset()
    {
        m_impl->stopWorker();
        m_impl->pendingEe.store(0u);
        g_ps2IopLocalEe = 0u;
        m_impl->moduleManager.reset();
        m_impl->loadOutcomes.clear();
        m_impl->loggedLoadPaths.clear();
        for (auto &service : m_impl->coreServices)
        {
            if (service)
            {
                service->reset();
            }
        }
        m_impl->emulator.reset();
        m_impl->refreshServiceModuleKeys();
        m_impl->rebuildRoutes();
    }

    ModuleLoadResult IopSubsystem::loadModule(std::string_view path, const void *arguments, uint32_t argumentSize)
    {
        IopLock guard(m_impl->mutex);
        const ParsedPs2Path parsed = parsePs2Path(path);
        if (!parsed)
            return {true, -1, -1};

        if (parsed.device != Ps2PathDevice::Rom0)
        {
            ModuleLoadResult physical = m_impl->emulator.loadModule(path, arguments, argumentSize);
            if (physical.moduleId > 0)
            {
                m_impl->moduleManager.observePhysicalLoad(physical.moduleId, path);
                m_impl->rebuildRoutes();
                return physical;
            }
        }

        ModuleLoadResult hle = m_impl->moduleManager.loadHle(path);
        if (hle.moduleId > 0)
        {
            m_impl->rebuildRoutes();
            if (parsed.device != Ps2PathDevice::Rom0)
                m_impl->recordLoadOutcome(path, true);
        }
        else
        {
            m_impl->recordLoadOutcome(path, false);
        }
        return hle;
    }

    ModuleLoadResult IopSubsystem::loadModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
    {
        IopLock guard(m_impl->mutex);
        // A buffer carries no path, so name it by the library it exports (UN5's MODULES.BIN is
        // sio2man, padman, mcman, mcserv, libsd, sdrdrv, modmidi, modhsyn, cdvdstm). Modules
        // we already provide as HLE stay HLE: the physical libsd would drive SPU2 registers
        // that are not emulated, and the physical pad/memory card stack would replace ours.
        std::vector<uint8_t> image;
        std::string name;
        if (detail::IopModuleLoader::readElfFromGuest(m_impl->host, guestAddress, image))
            name = detail::IopModuleLoader::exportLibraryName(image);
        if (!name.empty())
        {
            ModuleLoadResult hle = m_impl->moduleManager.loadHle(name);
            if (hle.moduleId > 0)
            {
                m_impl->rebuildRoutes();
                m_impl->host.log(LogLevel::Info, "[IOP:HLE] module buffer '" + name + "' kept as HLE");
                return hle;
            }
        }
        ModuleLoadResult physical = m_impl->emulator.loadModuleBuffer(guestAddress, arguments, argumentSize);
        if (physical.moduleId > 0 && !name.empty())
        {
            m_impl->moduleManager.observePhysicalLoad(physical.moduleId, name);
            m_impl->rebuildRoutes();
            m_impl->host.log(LogLevel::Info, "[IOP] module buffer '" + name + "' loaded");
        }
        else if (physical.moduleId <= 0)
        {
            m_impl->host.log(LogLevel::Warning, "[IOP:load-failed] module buffer '" + name + "'");
        }
        return physical;
    }

    bool IopSubsystem::stopModule(int32_t moduleId, int32_t *result)
    {
        IopLock guard(m_impl->mutex);
        if (m_impl->moduleManager.stopHle(moduleId, result))
        {
            m_impl->rebuildRoutes();
            return true;
        }
        if (!m_impl->emulator.stopModule(moduleId, result))
            return false;
        m_impl->moduleManager.observePhysicalStop(moduleId);
        m_impl->rebuildRoutes();
        return true;
    }

    void IopSubsystem::runEeCycles(uint64_t eeCycles) noexcept
    {
        Impl &impl = *m_impl;
        if (!impl.threaded)
        {
            impl.emulator.runEeCycles(eeCycles);
            return;
        }
        g_ps2IopLocalEe += eeCycles;
        if (g_ps2IopLocalEe >= Impl::kPublishEeCycles)
        {
            impl.addEeCycles(g_ps2IopLocalEe);
            g_ps2IopLocalEe = 0u;
        }
    }

    const ExecutionFault &IopSubsystem::fault() const noexcept
    {
        return m_impl->emulator.fault();
    }

    RpcAbi IopSubsystem::selectRpcAbi(const RpcAbiRequest &request) const
    {
        IopLock guard(m_impl->mutex);
        for (const auto &service : m_impl->coreServices)
        {
            if (service && m_impl->serviceActive(*service))
            {
                const RpcAbi selected = service->selectRpcAbi(request);
                if (selected != RpcAbi::RuntimeDefault)
                {
                    return selected;
                }
            }
        }
        return RpcAbi::RuntimeDefault;
    }

    bool IopSubsystem::canBindRpc(uint32_t sid) const noexcept
    {
        IopLock guard(m_impl->mutex);
        if (m_impl->routes.find(sid) != m_impl->routes.end())
        {
            return true;
        }
        return m_impl->emulator.hasRpcServer(sid);
    }

    RpcResult IopSubsystem::handleRpc(const RpcRequest &request)
    {
        IopLock guard(m_impl->mutex);
        if (Impl::threadRequested())
            m_impl->runPendingLocked();
        const auto route = m_impl->routes.find(request.sid);
        detail::IopService *hle = route != m_impl->routes.end() ? route->second : nullptr;

        RpcResult emulated = m_impl->emulator.handleRpc(request);
        if (emulated.handled || !hle)
        {
            return emulated;
        }
        return hle->handleRpc(request);
    }

    void IopSubsystem::onSifTransfer(const SifTransfer &transfer)
    {
        IopLock guard(m_impl->mutex);
        for (auto &service : m_impl->coreServices)
        {
            if (service && m_impl->serviceActive(*service))
            {
                service->onSifTransfer(transfer);
            }
        }
        m_impl->emulator.onSifTransfer(transfer);
    }

    uint32_t IopSubsystem::allocateMemory(uint32_t size, uint32_t alignment)
    {
        IopLock guard(m_impl->mutex);
        return m_impl->emulator.allocateMemory(size, alignment);
    }

    bool IopSubsystem::freeMemory(uint32_t address)
    {
        IopLock guard(m_impl->mutex);
        return m_impl->emulator.freeMemory(address);
    }

    bool IopSubsystem::readMemory(uint32_t address, void *destination, size_t size) const
    {
        IopLock guard(m_impl->mutex);
        return m_impl->emulator.readMemory(address, destination, size);
    }

    bool IopSubsystem::writeMemory(uint32_t address, const void *source, size_t size)
    {
        IopLock guard(m_impl->mutex);
        return m_impl->emulator.writeMemory(address, source, size);
    }

    bool IopSubsystem::zeroMemory(uint32_t address, size_t size)
    {
        IopLock guard(m_impl->mutex);
        return m_impl->emulator.zeroMemory(address, size);
    }

    bool IopSubsystem::isMemoryRange(uint32_t address, size_t size) const
    {
        return m_impl->emulator.isMemoryRange(address, size);
    }

    DebugSnapshot IopSubsystem::debugSnapshot() const
    {
        IopLock guard(m_impl->mutex);
        DebugSnapshot snapshot;
        snapshot.emulatorCycles = m_impl->emulator.cycles();
        snapshot.emulatorInstructions = m_impl->emulator.instructions();
        snapshot.emulatorLoadedModules = m_impl->emulator.loadedModuleCount();
        snapshot.emulatorThreads = m_impl->emulator.threadCount();
        snapshot.emulatorRpcServers = m_impl->emulator.rpcServerCount();
        snapshot.diagnostics = m_impl->loadOutcomes;
        if (!m_impl->lastError.empty())
        {
            snapshot.diagnostics.push_back(m_impl->lastError);
        }

        for (const auto &service : m_impl->coreServices)
        {
            DebugService row;
            row.name = service->name();
            row.sids.assign(service->sids().begin(), service->sids().end());
            row.active = m_impl->serviceActive(*service);
            service->appendDebugMetrics(row.metrics);
            snapshot.services.push_back(std::move(row));
        }
        return snapshot;
    }
}
