// v0.21.81 (me2-qa 002404; the same in every n06 run since v0.21.29): after a mission launch a client's Squad menu listed no ranks, and
// the host would have refused a purchase ("no level-up helper in this world").
//
// Why (ME2 dump, SFXGame.txt): squad ranks use the helper of the level's SFXSeqAct_CanSpendTallentPoints (PortGameLE2, LevelUpHelper).
// That action runs once as the mission starts (Show_Squad_Level_Weapons: may the Powers screen open?), and its Deactivated (#29114) is
// one line, `m_Helper = None`: nothing else refers to the helper, and the next garbage collection frees it. Only a world where the
// action hasn't run (a save loaded inside a mission, the Normandy) kept its ranks. Up to v0.21.28 the Powers screen's own helper was
// used in its place, which crashed once that was freed too (001885).
//
// So that one event is skipped: the action keeps the helper it was loaded with, and both go with the level. The action's outputs
// don't depend on it (Activated sets them), and a second run of the action finds its helper instead of None.
#include "RankHelperLE2.hpp"

#include <atomic>
#include <string>

#include "Core/Log.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {
namespace RankHelperLE2 {

using namespace Sdk;

namespace {
std::atomic<uint32_t> g_deactivatedName{0xFFFFFFFFu};
std::atomic<const void*> g_opClass{nullptr};
bool s_held = false;          // game thread: an action's helper was kept in world s_heldEpoch
uint64_t s_heldEpoch = 0;
double s_nextMs = 0;
} // namespace

bool HoldDeactivated(UObject* object, const FNameRaw& fname) {
    if (fname.Number != 0 || fname.Index != g_deactivatedName.load(std::memory_order_relaxed)) return false;
    EngineBridge& eb = EngineBridge::Get();
    const void* cls = g_opClass.load(std::memory_order_relaxed);
    if (!cls || eb.ClassOf(object) != cls || !eb.IsOnGameThread()) return false;
    s_held = true;
    s_heldEpoch = eb.WorldEpoch();
    static int s_logs = 0;
    if (s_logs < 20) { ++s_logs; Log("RankHelperLE2: " + eb.FullPath(object, 6) + " has run: its level-up helper is kept (the game would drop it here)"); }
    return true;
}

void OnLooked(bool found) {
    if (!s_held || s_heldEpoch != EngineBridge::Get().WorldEpoch()) return;
    COOP_EXPECT_MSG(found, "V281.rankhelper", "no level-up helper in this world although the Kismet action's was kept: no squad ranks here");
}

void Tick() {
    if (g_deactivatedName.load() != 0xFFFFFFFFu && g_opClass.load()) return;
    const double now = EngineBridge::NowMs();
    if (now < s_nextMs) return;   // a name not in the pools yet costs a whole walk
    s_nextMs = now + 2000.0;
    EngineBridge& eb = EngineBridge::Get();
    FNameRaw n{};
    if (g_deactivatedName.load() == 0xFFFFFFFFu && eb.FindName("Deactivated", n)) g_deactivatedName.store(n.Index);
    if (!g_opClass.load())
        if (UClass* c = eb.FindClass("SFXSeqAct_CanSpendTallentPoints")) g_opClass.store(c);
}

} // namespace RankHelperLE2
} // namespace ME3Coop
