// A stand-in for the car's libbsa.so, for the parts BsaClient uses. No phone ever answers.
#include "fake_bsa.h"
#include "wireless/bsa_client.h"

#include <chrono>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

using namespace carplay::wireless::bsa_abi;

namespace {
FakeBsa g;
std::atomic<uint64_t> g_connected{0};
std::atomic<void (*)(int, void*)> g_dg_cback{nullptr};
struct Ringing {
    std::mutex mu;
    std::vector<std::thread> threads;
    ~Ringing() { for (auto& t : threads) t.join(); }
} g_ringing;

bool alive() { return g_connected != 0 && g_connected == g.server; }
int done() { return alive() ? 0 : 105; }
} // namespace

extern "C" {
FakeBsa* fake_bsa() { return &g; }

#define INIT(name) int name(void*) { return 0; }
INIT(BSA_MgtOpenInit) INIT(BSA_MgtCloseInit) INIT(BSA_DmGetConfigInit) INIT(BSA_DmSetConfigInit)
INIT(BSA_DiscStartInit) INIT(BSA_DiscAbortInit) INIT(BSA_SecSetSecurityInit) INIT(BSA_SecBondInit)
INIT(BSA_SecRemoveDeviceInit) INIT(BSA_SecSpCfmReplyInit) INIT(BSA_SecAddDeviceInit) INIT(BSA_SecCloseACLInit)
INIT(BSA_DgEnableInit) INIT(BSA_DgDisableInit) INIT(BSA_DgOpenInit) INIT(BSA_DgCloseInit)

int BSA_MgtOpen(MgtOpen*) {
    if (g.server == 0 || g.refuses) { ++g.refused; return 107; }
    ++g.opens;
    g_connected = g.server.load();
    return 0;
}
int BSA_MgtClose(MgtClose*) { ++g.closes; const int st = done(); g_connected = 0; return st; }
int BSA_DmGetConfig(DmGetConfig* p) {
    if (!alive() || !g.answers) return 105;
    std::memset(p->raw + DmGetConfig::kOffsetBdAddr, 0x4c, 6);
    std::strcpy(reinterpret_cast<char*>(p->raw) + DmGetConfig::kOffsetName, "Tesla Model 3");
    return 0;
}
int BSA_DmSetConfig(DmGetConfig*) { return done(); }
int BSA_DiscStart(DiscStart*) { return done(); }
int BSA_DiscAbort(DiscAbort*) { return done(); }
int BSA_SecSetSecurity(SecSetSecurity*) { ++g.listens; return done(); }
int BSA_SecBond(SecBond*) { return done(); }
int BSA_SecRemoveDevice(SecBond*) { return done(); }
int BSA_SecSpCfmReply(SecSpCfmReply*) { return done(); }
int BSA_SecAddDevice(SecAddDevice*) { return done(); }
int BSA_SecCloseACL(SecCloseAcl*) { return done(); }
int BSA_DgEnable(DgEnable* p) { g_dg_cback = p->cback; return done(); }
int BSA_DgDisable(DgDisable*) { return done(); }
int BSA_DgClose(DgClose*) { return done(); }
int BSA_DgOpen(DgOpen*) {
    if (!alive()) { ++g.dead_calls; return 105; }
    ++g.calls;
    std::lock_guard<std::mutex> lk(g_ringing.mu);
    g_ringing.threads.emplace_back([server = g.server.load(), wait = g.ring_ms.load()] {
        for (int i = 0; i < wait; i += 10) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (g_connected != server || g.server != server) return; // nobody left to report it
        DgOpenMsg msg;
        msg.status = 1500;
        msg.uipc_channel = 255;
        g_dg_cback.load()(kDgOpenEvt, &msg);
    });
    return 0;
}

uint8_t UIPC_Open(uint8_t, void (*)(BtHdr*)) { return 0; }
void UIPC_Close(uint8_t) {}
uint8_t UIPC_SendBuf(uint8_t, BtHdr*) { return 0; }
uint32_t UIPC_Read(uint8_t, uint16_t*, uint8_t*, uint32_t) { return 0; }
uint8_t UIPC_Ioctl(uint8_t, uint32_t, void*) { return 0; }
void* GKI_getbuf(uint16_t) { return nullptr; }
void GKI_freebuf(void*) {}
}
