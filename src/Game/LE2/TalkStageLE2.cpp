// TalkStageLE2 (v0.21.337): two things a scene's Kismet does to "the player", which on a client is the squadmate we play, not Shepard.
//
// 1. Seats (E4675-1, me2-qa 004675/004680: the car ride of Kasumi's mission showed the sky while the reply wheel waited). A talk puts its
//    people on its stage's seats when it starts (exe+0xAF4E00): the conversation's player on Node1, the owner on Node2, the squad on
//    Pup1_1/Pup1_2, kept in BioStage.m_mapPlacement. The camera is raised by the speaker's height over its seat (exe+0xAF01A0), and a speaker
//    without a seat counts from height 0. When the talk starts here before the story takes our squadmate back, she has Shepard's seat. So at
//    the hand-back, with the conversation's player (RetargetConversationPlayer), the seats change too.
//    v0.21.338 (004696: the first reply wheel, opened 2.9 s before the hand-back, still showed the sky): at a wheel the speaker is "the
//    player" (GetConversationObject(-2), exe+0xA26464), which the game reads from the squad's player pawn (squad+0x3BC), and that is Shepard
//    while we play her. So while a talk runs here with our squadmate as its player, Shepard gets the empty Node1 at once (TalkSeatTick).
// 2. Clothes (E4680-1): SFXSeqAct_ToggleAppearanceChecked dresses only an SFXPawn_Player among its targets ("the player"). With a squadmate
//    played, nobody was dressed and the host's Shepard kept the armour here. We dress our Shepard as the script would.
#include <string>
#include <vector>

#include "Core/Log.hpp"
#include "EngineBridge.hpp"
#include "Network/NetManager.hpp"
#include "PortGame.hpp"
#include "PortHooks.hpp"
#include "PortSquad.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {

using namespace Sdk;

namespace {

struct Seat { FNameRaw name; std::string text; AActor* who; };

std::vector<Seat> SeatsOf(UObject* stage) {
    std::vector<Seat> out;
    EngineBridge& eb = EngineBridge::Get();
    const auto& el = Field<TArray<uint8_t>>(stage, BioStage_Placement);   // the map's elements; Count counts elements, not bytes
    if (!el.Data || el.Count <= 0 || el.Count > 64 || IsBadReadPtr(el.Data, static_cast<UINT_PTR>(el.Count) * PlacementPair_Size)) return out;
    for (int i = 0; i < el.Count; ++i) {
        const uint8_t* e = el.Data + static_cast<size_t>(i) * PlacementPair_Size;
        Seat s;
        s.name = Field<FNameRaw>(e, 0);
        s.who = Field<AActor*>(e, PlacementPair_Actor);
        s.text = eb.FNameToString(s.name);
        out.push_back(s);
    }
    return out;
}

std::string Say(const std::vector<Seat>& seats) {
    EngineBridge& eb = EngineBridge::Get();
    std::string t;
    for (const Seat& s : seats)
        if (s.who) t += (t.empty() ? "" : ", ") + s.text + " " + (eb.IsLiveObject(s.who) ? eb.NameWithNumber(s.who) : std::string("(gone)"));
    return t.empty() ? "nobody" : t;
}

bool Put(UObject* stage, AActor* who, const FNameRaw& seat) {
    Parms::SetActorToNode p{ who, seat };
    return EngineBridge::Get().Call(stage, "SetActorToNode", "BioStage", &p);
}

}  // namespace

namespace PortGame {

// conv's player was `from` (the squadmate we hand back) and is `to` (our Shepard) now: Shepard takes Node1; `from` takes Node2 when the talk
// is hers, else the seat Shepard had. A seat somebody else holds stays theirs.
void FixTalkSeats(UObject* conv, APawn* from, APawn* to) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* stage = Field<UObject*>(conv, Conversation_Stage);
    if (!stage || !eb.IsLiveObject(stage) || !eb.IsA(stage, "BioStage")) {
        Log("TalkStageLE2: " + eb.NameWithNumber(conv) + " has no stage at the hand-back: no seats to change");
        return;
    }
    const std::vector<Seat> seats = SeatsOf(stage);
    const Seat *node1 = nullptr, *node2 = nullptr, *hers = nullptr, *his = nullptr;
    for (const Seat& s : seats) {
        if (s.text == "Node1") node1 = &s;
        if (s.text == "Node2") node2 = &s;
        if (s.who == static_cast<AActor*>(from)) hers = &s;
        if (s.who == static_cast<AActor*>(to)) his = &s;
    }
    const std::string before = Say(seats);
    const bool ownerIsHer = Field<AActor*>(conv, Conversation_Owner) == static_cast<AActor*>(from);
    if (his && node1 && his == node1) { Log("TalkStageLE2: " + eb.NameWithNumber(stage) + ": our Shepard has Node1 already (" + before + ")"); return; }
    if (node1 && node1->who && node1->who != static_cast<AActor*>(from)) {
        Log("TalkStageLE2: " + eb.NameWithNumber(stage) + ": Node1 is somebody else's, seats left alone (" + before + ")");
        return;
    }
    FNameRaw n1{};
    if (node1) n1 = node1->name;
    else if (!eb.FindName("Node1", n1)) { Log("TalkStageLE2: no name Node1 here: seats left alone (" + before + ")"); return; }
    const Seat* next = nullptr;   // where she goes when she loses Node1
    if (hers && hers == node1) next = ownerIsHer && node2 && !node2->who ? node2 : (his ? his : nullptr);
    bool ok = true;
    if (node1 && node1->who) ok = Put(stage, nullptr, n1);
    ok = Put(stage, to, n1) && ok;          // takes him off his old seat
    if (next) ok = Put(stage, from, next->name) && ok;
    const std::vector<Seat> now = SeatsOf(stage);
    bool seated = false;
    for (const Seat& s : now) seated = seated || (s.text == "Node1" && s.who == static_cast<AActor*>(to));
    Log("TalkStageLE2: " + eb.NameWithNumber(conv) + " on " + eb.NameWithNumber(stage) + ": seats were " + before + "; now " + Say(now) + (ok ? "" : " (a call FAILED)"));
    COOP_EXPECT(seated, "V337.seat");
}

// Client, playing a squadmate: the talk that runs here seated her (Node2 when it is hers) and left Node1 empty. Ten times a second.
void TalkSeatTick() {
    static double s_nextMs = 0;
    static UObject* s_done = nullptr;   // the talk already looked after; compared only
    const double nowMs = EngineBridge::NowMs();
    if (nowMs < s_nextMs) return;
    s_nextMs = nowMs + 100.0;
    if (!NetManager::Get().IsClient()) { s_done = nullptr; return; }
    EngineBridge& eb = EngineBridge::Get();
    APawn* me = PortSquad::Get().PossessedPawn();
    APawn* shepard = PortSquad::Get().LocalShepard();
    if (!me || !shepard || me == shepard || !eb.IsLiveObject(shepard) || eb.IsPendingKill(shepard)) { s_done = nullptr; return; }
    ConvState c;
    if (!ReadConversation(c) || !c.conv || !eb.IsLiveObject(c.conv)) { s_done = nullptr; return; }
    if (Field<AActor*>(c.conv, Conversation_Player) != static_cast<AActor*>(me)) return;
    UObject* stage = Field<UObject*>(c.conv, Conversation_Stage);
    if (c.conv == s_done || !stage || !eb.IsLiveObject(stage) || !eb.IsA(stage, "BioStage")) return;
    const std::vector<Seat> seats = SeatsOf(stage);
    bool anybody = false;
    const Seat* node1 = nullptr;
    for (const Seat& s : seats) {
        anybody = anybody || s.who != nullptr;
        if (s.text == "Node1") node1 = &s;
        if (s.who == static_cast<AActor*>(shepard)) { s_done = c.conv; return; }   // he sits somewhere: the camera has a height
    }
    if (!anybody) return;   // the talk hasn't seated its people yet
    s_done = c.conv;
    if (node1 && node1->who) { Log("TalkStageLE2: " + eb.NameWithNumber(stage) + ": our Shepard has no seat and Node1 is taken (" + Say(seats) + "): left alone"); return; }
    FNameRaw n1{};
    if (node1) n1 = node1->name;
    else if (!eb.FindName("Node1", n1)) return;
    const bool ok = Put(stage, shepard, n1);
    const std::vector<Seat> now = SeatsOf(stage);
    bool seated = false;
    for (const Seat& s : now) seated = seated || (s.text == "Node1" && s.who == static_cast<AActor*>(shepard));
    Log("TalkStageLE2: " + eb.NameWithNumber(c.conv) + " runs here while we play " + eb.NameWithNumber(me) + ", entry " + std::to_string(c.entry) + ": seats were " + Say(seats) + "; now " +
        Say(now) + (ok ? "" : " (the call FAILED)"));
    COOP_EXPECT(seated, "V338.seat");
}

// Every ProcessEvent, before the script runs: one compare unless it is an op's Activated.
void ClothesAtOp(UObject* op, const FNameRaw& event) {
    if (event.Index != PortHooks::g_activatedName.load(std::memory_order_relaxed) || event.Number != 0) return;
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsOnGameThread() || !NetManager::Get().IsClient() || !eb.IsA(op, "SFXSeqAct_ToggleAppearanceChecked")) return;
    if (UObject* pc = eb.PC(); !pc || !eb.IsLiveObject(pc) || !eb.IsA(pc, "PlayerController")) return;   // v0.21.340 (E4733-1): freed by a load before our next tick
    APawn* me = eb.PlayerPawn();
    APawn* shepard = PortSquad::Get().LocalShepard();
    if (!me || !shepard || me == shepard || !eb.IsLiveObject(shepard) || eb.IsPendingKill(shepard) || !eb.IsA(shepard, "SFXPawn_Player") || eb.IsA(me, "SFXPawn_Player")) return;
    const auto& targets = Field<TArray<UObject*>>(op, SeqAction_Targets);
    bool forPlayer = false;
    for (int i = 0; targets.Data && i < targets.Count && i < 32; ++i) {
        if (targets.Data[i] == shepard) return;   // the script finds him itself
        forPlayer = forPlayer || targets.Data[i] == me || targets.Data[i] == eb.PC();
    }
    const auto& in = Field<TArray<uint8_t>>(op, SeqOp_InputLinks);
    if (!forPlayer || !in.Data || in.Count < 2) return;
    auto hit = [&](int i) { return (Field<uint32_t>(in.Data + static_cast<size_t>(i) * SeqInputLink_Stride, SeqInputLink_Flags) & SeqInputLink_bHasImpulse) != 0; };
    uint32_t& f = Field<uint32_t>(shepard, PlayerPawn_FlagsDB0);
    const bool was = (f & PlayerPawn_bUseCasualAppearance) != 0;
    const bool casual = hit(0) ? true : hit(1) ? false : !was;   // Casual, Combat, Toggle, as the script
    if (casual == was) return;
    f = casual ? (f | PlayerPawn_bUseCasualAppearance) : (f & ~PlayerPawn_bUseCasualAppearance);
    const double from = EngineBridge::NowMs();
    const bool ok = eb.Call(shepard, "UpdateAppearance", "SFXPawn_Player", nullptr);
    Log("TalkStageLE2: " + eb.FullPath(op) + " dresses the player; we play " + eb.NameWithNumber(me) + ", so our Shepard " + (casual ? "wears the casual clothes" : "wears the armour") +
        " now" + (ok ? "" : ": UpdateAppearance FAILED") + ", " + std::to_string(static_cast<int>(EngineBridge::NowMs() - from)) + " ms");
    COOP_EXPECT(ok, "V337.clothes");
}

}  // namespace PortGame
}  // namespace ME3Coop
