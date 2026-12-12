// Parte Win32 do OSD (ps2_osd.cpp): nome da CPU e tempo de CPU de cada thread do processo. Separada porque o
// windows.h e o raylib.h nao convivem no mesmo arquivo.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>
#include <cwchar>
#include <string>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <tlhelp32.h>
#include <intrin.h>
#include <pdh.h>
#pragma comment(lib, "pdh.lib")
#endif

struct Ps2OsdThreadTime
{
    std::string name;     // descricao da thread (SetThreadDescription); vazio = sem nome
    uint64_t cycles = 0;  // ciclos de CPU da thread (QueryThreadCycleTime: exato; o GetThreadTimes anda em passos de 15,6 ms)
    uint32_t tid = 0;
};

std::string ps2OsdCpuName()
{
    std::string name = "CPU";
#if defined(_WIN32)
    char buf[256] = {};
    DWORD size = sizeof(buf);
    if (RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "ProcessorNameString",
                     RRF_RT_REG_SZ, nullptr, buf, &size) == ERROR_SUCCESS)
    {
        name = buf;
        while (!name.empty() && name.back() == ' ')
            name.pop_back();
        while (!name.empty() && name.front() == ' ')
            name.erase(name.begin());
        const size_t proc = name.find(" Processor");
        if (proc != std::string::npos)
            name.erase(proc);
    }
    DWORD len = 0;
    GetLogicalProcessorInformation(nullptr, &len);
    std::vector<SYSTEM_LOGICAL_PROCESSOR_INFORMATION> info(len / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION) + 1);
    if (len && GetLogicalProcessorInformation(info.data(), &len))
    {
        int cores = 0, threads = 0;
        for (size_t i = 0; i < len / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION); ++i)
            if (info[i].Relationship == RelationProcessorCore)
            {
                ++cores;
                for (ULONG_PTR m = info[i].ProcessorMask; m; m &= m - 1)
                    ++threads;
            }
        if (cores)
            name += " (" + std::to_string(cores) + "C/" + std::to_string(threads) + "T)";
    }
#endif
    return name;
}

uint32_t ps2OsdCurrentThreadId()
{
#if defined(_WIN32)
    return GetCurrentThreadId();
#else
    return 0;
#endif
}

// Todas as threads do processo com o tempo de CPU (chamado a cada meio segundo pelo OSD).
std::vector<Ps2OsdThreadTime> ps2OsdSampleThreads()
{
    std::vector<Ps2OsdThreadTime> out;
#if defined(_WIN32)
    using GetDescFn = HRESULT(WINAPI *)(HANDLE, PWSTR *);
    static const GetDescFn s_getDesc = []
    {
        HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
        return k32 ? reinterpret_cast<GetDescFn>(GetProcAddress(k32, "GetThreadDescription")) : nullptr;
    }();
    static std::unordered_map<DWORD, std::string> s_names; // a descricao e posta no inicio de cada thread
    const DWORD pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return out;
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
    {
        if (te.th32OwnerProcessID != pid)
            continue;
        HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
        if (!h)
            continue;
        Ps2OsdThreadTime t;
        t.tid = te.th32ThreadID;
        auto it = s_names.find(t.tid);
        if (it == s_names.end() || it->second.empty())
        {
            std::string name;
            PWSTR desc = nullptr;
            if (s_getDesc && SUCCEEDED(s_getDesc(h, &desc)) && desc)
            {
                for (const wchar_t *p = desc; *p; ++p)
                    name.push_back(*p < 128 ? static_cast<char>(*p) : '?');
                LocalFree(desc);
            }
            it = s_names.insert_or_assign(t.tid, name).first;
        }
        t.name = it->second;
        ULONG64 cyc = 0;
        if (QueryThreadCycleTime(h, &cyc))
            t.cycles = cyc;
        CloseHandle(h);
        out.push_back(std::move(t));
    }
    CloseHandle(snap);
#endif
    return out;
}

// contador de ciclos (mesma base do QueryThreadCycleTime): o OSD mede a frequencia contra o relogio
uint64_t ps2OsdTsc()
{
#if defined(_WIN32)
    return __rdtsc();
#else
    return 0;
#endif
}

// Uso da GPU do processo como no Gerenciador de Tarefas: contadores "GPU Engine" (motor 3D) do Windows, somando as
// instancias pid_<nosso pid>_*. As consultas de tempo do OpenGL nao servem para isso aqui: a linha do tempo da GPU
// mistura o contexto da GS com o da janela e as esperas do present (dava ~98% sempre). -1 = indisponivel.
static double gpuUtilizationSample()
{
#if defined(_WIN32)
    static PDH_HQUERY s_query = nullptr;
    static PDH_HCOUNTER s_counter = nullptr;
    static bool s_failed = false;
    static bool s_primed = false;
    if (s_failed)
        return -1.0;
    if (!s_query)
    {
        if (PdhOpenQueryW(nullptr, 0, &s_query) != ERROR_SUCCESS ||
            PdhAddEnglishCounterW(s_query, L"\\GPU Engine(*engtype_3D)\\Utilization Percentage", 0, &s_counter) != ERROR_SUCCESS)
        {
            s_failed = true;
            std::fprintf(stderr, "[OSD] contador GPU Engine indisponivel\n");
            return -1.0;
        }
    }
    if (const PDH_STATUS st = PdhCollectQueryData(s_query); st != ERROR_SUCCESS)
    {
        static int s_logs = 0;
        if (s_logs++ < 3)
            std::fprintf(stderr, "[OSD] PdhCollectQueryData 0x%lx\n", static_cast<unsigned long>(st));
        return -1.0;
    }
    if (!s_primed) // contador de taxa: precisa de duas coletas
    {
        s_primed = true;
        return -1.0;
    }
    DWORD bytes = 0, count = 0;
    PdhGetFormattedCounterArrayW(s_counter, PDH_FMT_DOUBLE, &bytes, &count, nullptr);
    if (!bytes)
    {
        static int s_logs = 0;
        if (s_logs++ < 3)
            std::fprintf(stderr, "[OSD] GPU Engine sem instancias\n");
        return -1.0;
    }
    std::vector<unsigned char> buf(bytes);
    auto *items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W *>(buf.data());
    if (const PDH_STATUS st = PdhGetFormattedCounterArrayW(s_counter, PDH_FMT_DOUBLE, &bytes, &count, items); st != ERROR_SUCCESS)
    {
        static int s_logs = 0;
        if (s_logs++ < 3)
            std::fprintf(stderr, "[OSD] PdhGetFormattedCounterArray 0x%lx\n", static_cast<unsigned long>(st));
        return -1.0;
    }
    wchar_t prefix[32];
    swprintf(prefix, 32, L"pid_%lu_", GetCurrentProcessId());
    const size_t plen = wcslen(prefix);
    double sum = 0.0;
    for (DWORD i = 0; i < count; ++i)
        if (items[i].szName && wcsncmp(items[i].szName, prefix, plen) == 0 && items[i].FmtValue.CStatus == ERROR_SUCCESS)
            sum += items[i].FmtValue.doubleValue;
    return sum > 100.0 ? 100.0 : sum;
#else
    return -1.0;
#endif
}

// A coleta do PDH leva alguns ms com muitas instancias: roda numa thread propria (a cada 500 ms) para nao travar a janela.
double ps2OsdGpuUtilization()
{
    static std::atomic<double> s_value{-1.0};
    static std::once_flag s_once;
    std::call_once(s_once, []
    {
        std::thread([]
        {
#if defined(_WIN32)
            using SetDescFn = HRESULT(WINAPI *)(HANDLE, PCWSTR);
            if (HMODULE k32 = GetModuleHandleW(L"kernel32.dll"))
                if (auto fn = reinterpret_cast<SetDescFn>(GetProcAddress(k32, "SetThreadDescription")))
                    fn(GetCurrentThread(), L"OsdGpuSampler");
#endif
            for (;;)
            {
                s_value.store(gpuUtilizationSample(), std::memory_order_relaxed);
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
            }
        }).detach();
    });
    return s_value.load(std::memory_order_relaxed);
}
