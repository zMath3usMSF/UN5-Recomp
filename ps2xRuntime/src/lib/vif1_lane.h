// A VIF1 list on two cores. The vertex programs are the longest thing of a heavy scene, and a program begins with what
// the list uploads for it, not with what another one left: a list is cut at a program just loaded that starts at
// address 0. The helper runs the first part on a VIF1 and a VU1 of its own; the worker only walks that part (uploads,
// registers) and runs the second. The GIF packets go out in the order of the list. On with 8 logical processors or more.
// PS2_VU1_SPLIT=0: not done; =1: always;
// PS2_VU1_SPLIT=check: every list is run both ways and the packets are compared (slow).
#ifndef PS2_VIF1_LANE_H
#define PS2_VIF1_LANE_H
#include "runtime/ps2_memory.h"
#include "runtime/ps2_vu1.h"
#include <atomic>
#include <cstdint>
#include <vector>

// Packets kept while an earlier part of the list is still being run
struct Vif1Packets
{
    struct Packet
    {
        uint32_t off, size;
        int path;
        uint32_t csr;
    };
    std::vector<uint8_t> bytes;
    std::vector<Packet> pkts;
    void add(const uint8_t *data, uint32_t size, int path);
    void clear()
    {
        bytes.clear();
        pkts.clear();
    }
};

// What VIF1 keeps from one block of a list to the next
struct Vif1Carry
{
    uint32_t directRemainQw = 0u;
    bool directRemainHl = false;
    uint32_t mpgRemainBytes = 0u, mpgDest = 0u;
    std::vector<uint8_t> unpack; // an UNPACK whose data goes on in the next block
    uint32_t unpackNeed = 0u;
    std::vector<uint8_t> path2; // a PACKED/REGLIST tag whose data goes on in the next DIRECT
    uint64_t path2Need = 0u;
    bool path2Hl = false;
    bool none() const { return directRemainQw == 0u && mpgRemainBytes == 0u && unpackNeed == 0u && path2Need == 0u; }
};

struct Vif1Lane // the helper's
{
    alignas(16) uint8_t code[PS2_VU1_CODE_SIZE] = {};
    alignas(16) uint8_t data[PS2_VU1_DATA_SIZE] = {};
    uint64_t codeGen = 1;
    VIFRegisters regs{};
    Vif1Carry carry;
    uint32_t imageQwc = 0u;
    bool imageHl = false;
    VU1Interpreter vu{VU1Interpreter::Unit::VU1};
    Vif1Packets *out = nullptr; // (check only) instead of the GIF's queue
};

extern thread_local Vif1Lane *t_vif1Lane; // this thread is the helper
extern thread_local int t_vif1Walk;       // 1: no programs, no packets; 2: no packets
extern thread_local Vif1Packets *t_vif1Out; // packets are kept here
extern std::atomic<bool> *g_vif1OutReady;   // ... until this is set
void ps2Vif1OutFlush();                     // sends them and goes on without keeping
extern VU1Interpreter *g_ps2Vu1Main;        // ps2_runtime.cpp
extern std::atomic<uint64_t> g_vif1SplitLists, g_vif1HelperNs, g_vif1SplitWaitNs;

#endif
