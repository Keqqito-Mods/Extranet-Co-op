#include "PortTalk.hpp"
#include "StateNet.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "Core/Config.hpp"
#include "Core/GameInfo.hpp"
#include "Core/Log.hpp"
#include "Network/NetManager.hpp"
#include "Util/KeyNames.hpp"
#include "Util/Validation.hpp"
#include "GameState.hpp"
#include "EngineBridge.hpp"
#include "Gamepad.hpp"
#include "PortGame.hpp"
#include "PortHooks.hpp"
#include "PortPad.hpp"
#include "PortKismet.hpp"
#include "PortScenes.hpp"
#include "PortSquad.hpp"

namespace ME3Coop {

namespace PortHooks {
std::atomic<bool> g_blockWheel{ false };
std::atomic<uint32_t> g_selectResponseName{ 0xFFFFFFFFu };
std::atomic<uint32_t> g_handleEventName{ 0xFFFFFFFFu };
std::atomic<const void*> g_convHandlerClass{ nullptr };
std::atomic<const void*> g_pcConvHandlerClass{ nullptr };
std::atomic<uint32_t> g_swallowedPicks{ 0 };
std::atomic<uint32_t> g_sfUpdateName{ 0xFFFFFFFFu };
void OnConvHandlerUpdated(UObject* handler) { PortTalk::Get().OnConvHandlerUpdated(handler); }
}

static constexpr double kPendingTtlMs = 90000.0;

PortTalk& PortTalk::Get() {
    static PortTalk instance;
    return instance;
}

// The wheel's text for reply `index` (its paraphrase, else the full line), and whether the wheel greys it out
// (GUI_STYLE_ILLEGAL = 4 in ME1's EConvGUIStyles; ME2's enum is assumed to match). The engine's returned strings are
// left to it, as GetMapName's are (a few per wheel).
static std::string ReplyLabel(UObject* conv, int32_t index) {
    EngineBridge& eb = EngineBridge::Get();
    Sdk::Parms::ReplyParaphrase p{ index, { nullptr, 0, 0 } };
    std::string text;
    if (eb.Call(conv, "GetReplyParaphraseText", "BioConversation", &p)) text = EngineBridge::FStringToUtf8(p.ReturnValue);
    if (text.empty()) {
        Sdk::Parms::ReplyText t{ index, 1u, { nullptr, 0, 0 } };
        if (eb.Call(conv, "GetReplyText", "BioConversation", &t)) text = EngineBridge::FStringToUtf8(t.ReturnValue);
    }
    if (text.size() > 76) text = text.substr(0, 73) + "...";
    return text.empty() ? "..." : text;
}
// The wheel is on screen (the game's own wheel waits for this: BioSFHandler_Conversation in ME1's script). The replies
// are known from the start of the NPC's line, so a vote timed from them ran out before the wheel showed (run 000095).
static bool WheelShown(UObject* conv) {
    Sdk::Parms::BoolReturn r{ 0 };
    return EngineBridge::Get().Call(conv, "NeedToDisplayReplies", "BioConversation", &r) && r.ReturnValue != 0;
}
static bool ReplyGreyed(UObject* conv, int32_t index) {
    Sdk::Parms::ReplyStyle p{ index, 0, {} };
    return EngineBridge::Get().Call(conv, "GetReplyGUIStyle", "BioConversation", &p) && p.ReturnValue == 4;
}

// v0.20.134 (ME1, the 8 Nov session's B1: Player 2's vote box listed the questions under "Investigate" before the host opened
// it). ME1's wheel (SFXGame.txt BioSFHandler_Conversation.UpdateConversationOptions) shows the investigate replies
// (GetReplyCategory 5) only in its Investigate submenu (m_bDisplayInvestigateSubMenu), with "Return". At the top level the
// first of them is the "Investigate" entry that opens the submenu (itself when it is the only one), the others don't show.
// The bits of the replies the host's wheel shows at level `sub` (1 = the submenu); `inv` = how many investigate replies.
// ME2's investigate replies are ordinary wheel slots: every reply shows.
// v0.21.12 (A6, the 13-14 Nov session: the clients' box showed only Goodbye): at the top level with 2+ investigate replies, the first
// one's slot is the box's "Investigate" entry (`invEntry`, shown and votable); a vote for it opens the host's submenu.
static uint16_t WheelLevelMask(UObject* conv, uint8_t count, int sub, int& inv, int& invEntry) {
    inv = 0;
    invEntry = -1;
#if ME_GAME == 1
    int32_t cat[kMaxDialogueReplies] = {};
    for (uint8_t i = 0; i < count; ++i) {
        Sdk::Parms::ReplyCategory p{ i, 0 };
        cat[i] = EngineBridge::Get().Call(conv, "GetReplyCategory", "BioConversation", &p) ? p.ReturnValue : 0;
        if (cat[i] == Sdk::ReplyCategory_Investigate) ++inv;
    }
    uint16_t mask = 0;
    bool first = false;
    for (uint8_t i = 0; i < count; ++i) {
        const bool investigate = cat[i] == Sdk::ReplyCategory_Investigate;
        bool shown;
        if (sub) shown = investigate;
        else if (investigate) {   // 2+: the first is the submenu's entry, not a reply
            shown = !first;
            if (!first && inv >= 2) invEntry = i;
            first = true;
        }
        else shown = true;
        if (shown) mask |= static_cast<uint16_t>(1u << i);
    }
    return mask;
#else
    (void)conv; (void)sub;
    return static_cast<uint16_t>(count >= 16 ? 0xFFFFu : (1u << count) - 1u);
#endif
}

// v0.20.134: the host's live BioSFHandler_Conversation with its wheel filled (kept by its GObjects slot; a scan at most once a second)
UObject* PortTalk::HostConvHandler(double now) {
#if ME_GAME == 1
    EngineBridge& eb = EngineBridge::Get();
    auto filled = [&](UObject* h) { return (Field<uint32_t>(h, Sdk::ConvHandler_Flags) & Sdk::ConvHandler_bDisplayingWheel) != 0; };
    if (m_hostConvHandler && eb.IsLiveAt(m_hostConvHandler, m_hostConvHandlerIdx) && !eb.IsPendingKill(m_hostConvHandler) &&
        filled(m_hostConvHandler))
        return m_hostConvHandler;
    m_hostConvHandler = nullptr;
    if (now < m_handlerScanMs) return nullptr;
    m_handlerScanMs = now + 1000.0;
    UClass* cls = eb.FindClass("BioSFHandler_Conversation");
    TArray<UObject*>* objs = eb.GObjects();
    for (int32_t i = 0; cls && objs && i < objs->Count; ++i) {
        UObject* o = objs->Data[i];
        if (!o || eb.ClassOf(o) != cls || eb.IsPendingKill(o) || strncmp(eb.Name(o), "Default__", 9) == 0 || !filled(o)) continue;
        m_hostConvHandler = o;
        m_hostConvHandlerIdx = i;
        return o;
    }
    return nullptr;
#else
    (void)now;
    return nullptr;
#endif
}

void PortTalk::Initialize() {
    for (int& v : m_votes) v = -1;
    NetManager::Get().RegisterHandler(PacketType::DialogueStateSync, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        memcpy(&m_state, d, sizeof(m_state));
        m_stateMs = EngineBridge::NowMs();   // the countdown runs on from here between resends (ME3 v0.15.1)
        // v0.19.68b (ME2; ME3 v0.18.8 R2): the host's path through its conversation (its state is sent on every change)
        if (!m_state.active) { m_trailResRef = 0; m_hostTrail.clear(); }
        else {
            if (m_state.conversationResRef != m_trailResRef) { m_trailResRef = m_state.conversationResRef; m_hostTrail.clear(); }
            const int32_t e = m_state.currentEntry;
            if (e >= 0 && (m_hostTrail.empty() || m_hostTrail.back() != e)) {
                m_hostTrail.push_back(e);
                if (m_hostTrail.size() > 128) m_hostTrail.erase(m_hostTrail.begin());
            }
        }
    });
    NetManager::Get().RegisterHandler(PacketType::DialogueVote, [this](uint8_t slot, const uint8_t* d, size_t) {
        DialogueVotePacket v; memcpy(&v, d, sizeof(v));
        HandleVote(slot, v);
    });
    NetManager::Get().RegisterHandler(PacketType::DialogueChoice, [this](uint8_t, const uint8_t* d, size_t) {
        if (!NetManager::Get().IsClient()) return;
        DialogueChoicePacket p; memcpy(&p, d, sizeof(p));
        // kind 0: the reply list position; 1: (ME2) a paragon/renegade interrupt; 2 (v0.19.10): position << 16 | reply node
        if (p.kind > 2) return;
        m_pending.push_back({ p, EngineBridge::NowMs(), false });
        while (m_pending.size() > 16) m_pending.pop_front();
        const std::string what = p.kind == 1 ? "took the interrupt (type " + std::to_string(p.reply) + ")"
                               : p.kind == 2 ? "picked reply " + std::to_string(p.reply >> 16) + " (node " + std::to_string(p.reply & 0xFFFF) + ")"
                                             : "picked reply " + std::to_string(p.reply);
        Log(std::string("PortTalk: the host ") + what + " at entry " + std::to_string(p.entry) + " of conversation " +
            std::to_string(p.conversationResRef) + " (#" + std::to_string(p.seq) + ")");
    });
}

void PortTalk::OnSessionEnded() {
    PortHooks::g_blockWheel.store(false);
    m_pending.clear();
    m_notHereResRef = 0;
    m_wheelDecidedOn = nullptr;
    m_wheelLoggedResRef = 0;
    m_lastConv = nullptr;
    m_lastEntry = m_lastSelected = -1;
    m_state = DialogueStatePacket{};
    m_lastHostResRef = 0; m_lastHostTalkMs = 0; m_staleSinceMs = 0;   // v0.19.134
    m_stateMs = 0;   // v0.20.10: the host's voting setting is unknown again
    m_voteEntry = m_myVoteEntry = -1;
    m_voteDone = m_voteUnwatched = m_voteDeciding = false;
    m_myVote = -1;
    m_voteKeysDown = 0;
    m_armedVote = -1;
    for (int& v : m_votes) v = -1;
    m_voteSub = -1;   // v0.20.134
    m_hostConvHandler = nullptr;
    m_hostConvHandlerIdx = -1;
    m_handlerMissLogged = false;
    m_handlerMisses = 0;
    m_handlerMissCountMs = 0;
}

void PortTalk::Tick() {
    NetManager& net = NetManager::Get();
    const bool mirror = GameState::Get().Settings().dialogueMirror.load();
    bool block = net.IsClient() && net.IsHandshaken() && mirror;
    // ME1 v0.21.6 (session 14 Nov H1: our galaxy-map use started Joker's nor20_virmire_open_dlg here, which the host never had, and
    // our 5 picks were swallowed: a soft lock): outside a mission, a conversation of our own that the host hasn't run for 1.5 s
    // takes our own picks
    const bool own = block && OwnTalkHere(EngineBridge::NowMs());
    if (own) block = false;
    if (PortHooks::g_blockWheel.load() != block) {
        PortHooks::g_blockWheel.store(block);
        Log(std::string("PortTalk: our own reply wheel is ") + (block ? "off (the host picks; SelectResponse " +
            std::string(PortHooks::g_selectResponseName.load() != 0xFFFFFFFFu ? "resolved)" : "NOT resolved yet)") :
            own ? "ours in conversation " + std::to_string(m_ownTalkResRef) + " (the host isn't in it)" : std::string("ours again")));
    }
    if (!net.IsActive() || !mirror) return;
    if (net.IsHost()) HostTick(); else ClientTick(EngineBridge::NowMs());
}

// v0.20.57 (ME1 review O4; WORKLIST_2026-10-31 "Also", 000470: the client saw "Investigate / Goodbye" while the host picked):
// as ME3's WorldSync::OnConversationOptionsUpdated, a client in the host's conversation sees its lines, subtitles and camera
// but not a wheel it can't use (its picks are swallowed; the host's pick or the vote answers it). ME1's wheel handler fills
// the wheel in its per-frame Update (m_bDisplayingWheel rises) and stays filled until the replies go; right after that Update
// we call the panel's own HideWheel, as the handler does itself. In a mission every conversation here is the host's; elsewhere
// only the one the host's state names. The setting "Hide my reply wheel (client)" turns it off.
void PortTalk::OnConvHandlerUpdated(UObject* handler) {
#if ME_GAME == 1
    if (!handler) return;
    const bool showing = (Field<uint32_t>(handler, Sdk::ConvHandler_Flags) & Sdk::ConvHandler_bDisplayingWheel) != 0;
    if (!showing) { if (m_wheelDecidedOn == handler) m_wheelDecidedOn = nullptr; return; }
    if (m_wheelDecidedOn == handler) return;   // this filled wheel was decided on
    m_wheelDecidedOn = handler;
    if (!GameState::Get().Settings().hideClientWheel.load() || !NetManager::Get().IsClient()) return;
    EngineBridge& eb = EngineBridge::Get();
    PortGame::ConvState c;
    const bool have = PortGame::ReadConversation(c) && c.active;
    const bool hostPicks = eb.InMission() || (have && m_state.active && m_state.conversationResRef == c.resRef);
    if (!hostPicks) return;
    UObject* panel = Field<UObject*>(handler, Sdk::SFHandler_Panel);
    bool ok = false;
    if (panel && eb.IsLiveObject(panel)) {
        static wchar_t s_name[] = L"HideWheel";
        Sdk::Parms::InvokeMethod p{};
        p.sMethodName = { s_name, 10, 10 };   // with the terminating zero, as FStrings count
        ok = eb.Call(panel, "InvokeMethod", "BioSFPanel", &p);
    }
    const int32_t resRef = have ? c.resRef : 0;
    if (m_wheelLoggedResRef != resRef || !ok) {
        m_wheelLoggedResRef = resRef;
        Log("PortTalk: hid our reply wheel in conversation " + std::to_string(resRef) + " (the host picks" +
            std::string(eb.InMission() ? ", a mission" : "") + ")" + (ok ? "" : panel ? " - InvokeMethod(HideWheel) FAILED" : " - the handler has no panel"));
    }
#else
    (void)handler;
#endif
}

bool PortTalk::OwnTalkHere(double now) {
    if (GameInfo::kGameId != 1 || EngineBridge::Get().InMission()) { m_ownTalkResRef = 0; return false; }
    PortGame::ConvState c;
    if (!PortGame::ReadConversation(c) || !c.active || c.ended || !c.resRef ||
        (m_state.active && m_state.conversationResRef == c.resRef) || c.resRef == m_lastHostResRef) {
        m_ownTalkResRef = 0;
        return false;
    }
    if (c.resRef != m_ownTalkResRef) { m_ownTalkResRef = c.resRef; m_ownTalkSinceMs = now; }
    return now - m_ownTalkSinceMs >= 1500.0;
}

void PortTalk::DropHostPicks(const char* why) {
    m_dropPicksUntilMs = EngineBridge::NowMs() + 5000.0;
    if (!m_pending.empty()) Log("PortTalk: " + std::to_string(m_pending.size()) + " host pick(s) dropped (" + why + ")");
    m_pending.clear();
}

void PortTalk::HostTick() {
    PortGame::ConvState c;
    const bool have = PortGame::ReadConversation(c);
    if (have && c.active && !c.ended && c.replies.size() >= 2) PortKismet::Get().NoteWheelConversation(c.conv);   // v0.20.51
    HostVoteTick(have ? &c : nullptr, EngineBridge::NowMs());
    OpenWheelTick(have ? &c : nullptr, EngineBridge::NowMs());   // ME2 v0.21.60
    if (!have) { m_lastConv = nullptr; m_lastEntry = m_lastSelected = -1; m_lastActivated = false; return; }
    if (c.conv != m_lastConv) { m_lastConv = c.conv; m_lastEntry = c.entry; m_lastSelected = c.selected; m_lastActivated = false; return; }
    // ME2: the host took a paragon/renegade interrupt (bActivated rose).
    bool enabled = false, activated = false;
    int type = 0;
    if (PortGame::ReadInterrupt(c.conv, enabled, activated, type)) {
        if (activated && !m_lastActivated && NetManager::Get().ConnectedClientCount() > 0) {
            DialogueChoicePacket p{};
            p.kind = 1;
            p.seq = ++m_seq;
            p.conversationResRef = c.resRef;
            p.entry = c.entry;
            p.reply = type;
            NetManager::Get().Broadcast(CH_WORLD, p, true);
            Log("PortTalk: host took the interrupt (type " + std::to_string(type) + ") at entry " + std::to_string(c.entry) + " of conversation " +
                std::to_string(c.resRef) + "; sent #" + std::to_string(p.seq));
        }
        m_lastActivated = activated;
    }
    const bool picked = c.selected >= 0 && (c.selected != m_lastSelected || c.entry != m_lastEntry);
    m_lastEntry = c.entry;
    m_lastSelected = c.selected;
    if (!picked || NetManager::Get().ConnectedClientCount() == 0) return;
    // v0.19.10 (Cowork's v0.19.9 run 000356: the client's ME2 wheel can differ from ours): the reply node goes with the
    // position (kind 2), so a client answers with the same node wherever its wheel lists it.
    DialogueChoicePacket p{};
    const bool node = c.selected < static_cast<int32_t>(c.replies.size()) && c.selected < 0x7FFF && c.replies[c.selected] >= 0 && c.replies[c.selected] < 0x10000;
    p.kind = node ? 2 : 0;
    p.seq = ++m_seq;
    p.conversationResRef = c.resRef;
    p.entry = c.entry;
    p.reply = node ? (c.selected << 16) | c.replies[c.selected] : c.selected;
    NetManager::Get().Broadcast(CH_WORLD, p, true);
    Log("PortTalk: host picked reply " + std::to_string(c.selected) + (node ? " (node " + std::to_string(c.replies[c.selected]) + ")" : std::string()) +
        " at entry " + std::to_string(c.entry) + " of conversation " +
        std::to_string(c.resRef) + " (" + EngineBridge::Get().FullPath(c.conv, 4) + "); sent #" + std::to_string(p.seq));
}

// ME2 v0.21.60 (me2-qa 002074, G7: a recipe walked the host away from conversation 492's wheel at entry 17 with no reply; the talk
// stayed open in the background and its story kept Garrus lent; nothing on the host said so): the host's own conversation waiting on
// a wheel (2+ replies, no pick) for 30 s while the host's game mode is no longer Conversation/Cinematic is a wheel left open:
// COOP_EXPECT V260.hostwheel fails once per conversation entry. A wheel in Conversation mode is a player thinking (StuckWatch
// judges that one).
void PortTalk::OpenWheelTick(const PortGame::ConvState* c, double now) {
#if ME_GAME == 2
    const bool waiting = c && c->active && !c->ended && !c->ambient && c->replies.size() >= 2 && c->selected < 0;
    if (!waiting) { m_openWheelConv = nullptr; m_openWheelSinceMs = 0; return; }
    if (c->conv != m_openWheelConv || c->entry != m_openWheelEntry) {
        m_openWheelConv = c->conv; m_openWheelEntry = c->entry; m_openWheelSinceMs = now; m_openWheelFlagged = false;
        return;
    }
    const int mode = EngineBridge::Get().CurrentGameMode();
    if (PortGame::IsConversationMode(mode) || PortGame::IsCinematicMode(mode)) { m_openWheelSinceMs = now; return; }   // in the talk
    if (m_openWheelFlagged || now - m_openWheelSinceMs < 30000.0) return;
    m_openWheelFlagged = true;
    char d[200];
    snprintf(d, sizeof(d), "the host's conversation %d waits on a %d-reply wheel at entry %d with no pick for %.0f s while its game mode is %s (left open)",
             static_cast<int>(c->resRef), static_cast<int>(c->replies.size()), static_cast<int>(c->entry), (now - m_openWheelSinceMs) / 1000.0, PortGame::ModeName(mode));
    COOP_EXPECT_MSG(false, "V260.hostwheel", d);
#else
    (void)c; (void)now;
#endif
}

// v0.19.68b (ME2; ME3 v0.18.8 R2, v0.18.22 S7, v0.18.34 H7 back-port): our copy of the host's conversation can fall behind (a
// late start, a line that waits for its sound). Three or more of the host's lines behind, with no wheel up, our line is skipped
// (BioConversation.SkipNode) every 0.3 s; a line that refuses the skip and has one continuation is answered with it (QueueReply 0,
// then SkipNode again), as a pick is. Two lines behind plays on (ME3 H7: a rejoin left clients exactly 2 behind).
// ME1 v0.21.9 (the 13 Nov session's A5: the clients' copy of Kaidan's talk ran ~10 s behind, the host's last pick at entry 80 came
// while ours was at 72, the copy was ended mid-talk and the clients were stuck until the host talked again): ME1 too
// (BioConversation.SkipNode, SFXGame_classes.h LE1).
void PortTalk::CatchUpTick(double now) {
    constexpr int kCatchUpLines = 3;
    if ((GameInfo::kGameId != 2 && GameInfo::kGameId != 1) || !NetManager::Get().IsClient() || m_hostTrail.size() < static_cast<size_t>(kCatchUpLines)) return;
    PortGame::ConvState c;
    if (!PortGame::ReadConversation(c) || !c.active || c.ended || c.resRef != m_trailResRef) return;
    if (c.conv != m_catchConv) { m_catchConv = c.conv; m_catchSkips = 0; m_catchNextMs = 0; m_catchLongLogged = false; m_catchLastHow.clear(); }
    if (now < m_catchNextMs || m_catchSkips >= 60 || c.entry < 0) return;
    int at = -1;
    for (int i = static_cast<int>(m_hostTrail.size()) - 1; i >= 0; --i) if (m_hostTrail[i] == c.entry) { at = i; break; }
    const int behind = at < 0 ? 0 : static_cast<int>(m_hostTrail.size()) - 1 - at;
    if (behind < kCatchUpLines || c.replies.size() >= 2) return;   // a wheel: the host's pick answers it
    m_catchNextMs = now + 300.0;
    EngineBridge& eb = EngineBridge::Get();
    Sdk::Parms::BoolReturn sk{ 0 };
    eb.Call(c.conv, "SkipNode", "BioConversation", &sk);
    std::string how = sk.ReturnValue ? "SkipNode ok" : "SkipNode refused";
    if (!sk.ReturnValue && c.replies.size() == 1 && c.replies[0] >= 0 && c.selected < 0) {
        const bool q = PortGame::ChooseReply(c.conv, 0);
        Sdk::Parms::BoolReturn sk2{ 0 };
        if (q) eb.Call(c.conv, "SkipNode", "BioConversation", &sk2);
        how = !q ? "SkipNode refused, QueueReply(0) refused" : sk2.ReturnValue ? "SkipNode refused; QueueReply(0) + SkipNode ok" : "SkipNode refused; QueueReply(0) ok, SkipNode refused again";
    }
    const bool first = m_catchSkips++ == 0;
    if (first) m_catchSinceMs = now;
    if (first || how != m_catchLastHow || (!m_catchLongLogged && now - m_catchSinceMs > 3000.0)) {
        if (!first && now - m_catchSinceMs > 3000.0) m_catchLongLogged = true;
        m_catchLastHow = how;
        Log("PortTalk: catching up the host's conversation " + std::to_string(m_trailResRef) + ": we are at entry " + std::to_string(c.entry) + ", " +
            std::to_string(behind) + " of the host's lines behind (host at " + std::to_string(m_hostTrail.back()) + "); " + how + " (" +
            std::to_string(c.replies.size()) + " replies)" + (m_catchSkips > 1 ? "; try " + std::to_string(m_catchSkips) : ""));
    }
}

// ME2 v0.21.34 (me2-qa 001925/001932, BlbGtl: after the host's boarding conversation ended the client sat on a 4-reply wheel of a
// conversation the host didn't have ("Investigate | Rewriting is unethical | Let's go. | They're just machines"), StuckWatch "STUCK
// cinematic ... host: none" to the end of the run. In a mission every conversation here is the host's to pick (our wheel is off), so a
// wheel the host has no conversation for is never answered. ME1's own-talk rule (v0.21.6) covers only places outside a mission.
// In an ME2 mission: the host in no conversation for 15 s and ours standing still on a wheel (2+ replies, no pick) for 15 s -> ours
// is ended (EndStaleConversation). A point of interest's conversation (a personal screen) is never touched.
// ME2 v0.21.39 (me2-qa 001964: the host's 492 ended at 10:05:46 by the recipe's goto; 1 s later our 492 was gone from the world's
// conversation slot ("nothing read"), but its 5-reply wheel and the Cinematic game mode stayed on screen, no HUD, STUCK cinematic 226 s):
// 3 s after the host's talk ended, with no conversation here, the host in play (StateNet mode.player1 Kind None) and no cinematic of
// our own playing, a Conversation/Cinematic game mode or a shown conversation GUI is a leftover: cleared (PortGame's hook: ME2 hides
// the conversation GUI and leaves those modes). Up to 3 tries, 3 s apart, per host talk.
// v0.21.41 (me2-qa 001975: the host's state went off at its pick, our 492 took the pick and ran its last lines until 4 s after, but this
// tick looked at 3 s, saw it running and disarmed for good; the leftover Cinematic mode came a second later, STUCK 200 s): it now keeps
// watching for 60 s after the host's end, and its 3 s count starts when no conversation runs here any more.
// v0.21.56 (me2-qa 002099: the client sat in its own pre-mission screens, Powers and Squad Weapons, through the host's 492; our copy
// ended under them; 80 s after the host's end the recipe's Escapes closed the screens and the Cinematic mode beneath came back, no
// HUD, STUCK cinematic 200 s): the 60 s run from the later of the host's end and our last GUI screen (MenuAfter), up to 10 minutes.
bool PortTalk::LeftoverWindowOver(double now, double fromMs) const {
    const double from = m_lastMenuMs > fromMs ? m_lastMenuMs : fromMs;
    return now - from > 60000.0 || now - fromMs > 600000.0;
}

void PortTalk::LeftoverTick(double now, bool hostTalk) {
    if (hostTalk || m_leftoverFromMs <= 0 || m_leftoverTries >= 3) return;
    if (LeftoverWindowOver(now, m_leftoverFromMs)) { m_leftoverFromMs = 0; return; }
    PortGame::ConvState c;
    if (PortGame::ReadConversation(c) && c.active && !c.ended && !c.ambient) { m_leftoverQuietMs = 0; return; }   // a conversation runs here
    if (m_leftoverQuietMs <= 0) m_leftoverQuietMs = now;
    if (now - m_leftoverQuietMs < 3000.0 * (m_leftoverTries + 1)) return;
    int32_t hm[3] = { 0, 0, 0 };
    // the host in play: its StuckWatch kind None, or Conversation (1) while its talk state says none (an ambient conversation, v0.21.40)
    if (!StateNet::PeerValue(kSlotHost, "mode.player1", StateNet::Field::Mode, hm) || !(hm[0] == 0 || (hm[0] == 1 && !m_state.active))) return;
    const int mode = EngineBridge::Get().CurrentGameMode();
    std::string ours;
    if (PortScenes::Get().OurCinematicPlaying(&ours)) {
        // v0.21.56: say once per host talk when a leftover-looking mode is left alone for a cinematic of ours
        if ((PortGame::IsConversationMode(mode) || PortGame::IsCinematicMode(mode)) && !m_leftoverOursLogged) {
            m_leftoverOursLogged = true;
            Log("PortTalk: " + std::string(PortGame::ModeName(mode)) + " game mode " + std::to_string(static_cast<int>((now - m_leftoverFromMs) / 1000.0)) +
                " s after the host's conversation ended: left alone, a cinematic of ours plays (" + ours + ")");
        }
        return;
    }
    // v0.21.44 (me2-qa 001983-001985): v0.21.43's GUI-only pass (no leftover mode) is gone: rebuilding the panel's options drew an empty
    // wheel ring and hid the weapon panel, even after an ordinary Normandy talk. Only a leftover Conversation/Cinematic mode is cleared.
    if (!PortGame::IsConversationMode(mode) && !PortGame::IsCinematicMode(mode)) return;   // nothing left over (yet): still watching
    ++m_leftoverTries;
    std::string how;
    const bool ok = PortGame::ClearConversationLeftovers(how);
    if (how.empty()) { m_leftoverFromMs = 0; return; }   // no hook (ME1)
    Log("PortTalk: " + std::string(PortGame::ModeName(mode)) + " game mode left " + std::to_string(static_cast<int>((now - m_leftoverFromMs) / 1000.0)) +
        " s after the host's conversation ended, no conversation here, the host in play: " + (ok ? "cleared (" : "clearing FAILED (") + how + "); game mode now " +
        PortGame::ModeName(EngineBridge::Get().CurrentGameMode()) + " (try " + std::to_string(m_leftoverTries) + ")");
}

// ME2 v0.21.54 (automation round 9 Dec: a COOP_EXPECT for every fix since 25 Nov): what v0.21.33-44 fixed, checked in every run.
// 20 s after the host's conversation ended, with the host in play (its StateNet mode, as LeftoverTick reads it) and no cinematic of
// ours, the client has no copy of that conversation left (v0.21.33-38: a wheel waiting for a host pick that never comes) and no
// Conversation/Cinematic game mode with no conversation here (v0.21.39-44). A conversation of our own (another resref: a point of
// interest, a datapad) gives no verdict. Once per host talk; given up 60 s after the end (the host never back in play).
void PortTalk::ExpectNoLeftoverTick(double now, bool hostTalk) {
#if ME_GAME == 2
    // v0.21.72 (me2-qa 002311: neither PASS nor FAIL, and no line said why): a talk given up without a verdict logs what it last waited for
    static const char* s_waits = "20 s to pass";
    auto giveUp = [&](const char* why) {
        if (m_expectEndMs > 0) {
            char g[220];
            snprintf(g, sizeof(g), "PortTalk: V234.staletalk: no verdict %.0f s after the host's conversation %d ended: %s (last waited for: %s)",
                     (now - m_expectEndMs) / 1000.0, static_cast<int>(m_expectResRef), why, s_waits);
            Log(g);
        }
        m_expectEndMs = 0;
        s_waits = "20 s to pass";
    };
    if (hostTalk) { giveUp("the host talks again"); return; }
    if (m_expectEndMs <= 0) return;
    if (now - m_expectEndMs < 20000.0) { s_waits = "20 s to pass"; return; }
    // v0.21.56 (me2-qa 002099): our own GUI screens over a leftover hid it from the verdict; it comes 20 s after the last one closed
    if (m_lastMenuMs > m_expectEndMs && now - m_lastMenuMs < 20000.0) {
        s_waits = "our own menu screens to be closed for 20 s";
        if (now - m_expectEndMs > 600000.0) giveUp("10 minutes over");
        return;
    }
    if (LeftoverWindowOver(now, m_expectEndMs)) { giveUp("the time is over"); return; }
    int32_t hm[3] = { 0, 0, 0 };
    if (!StateNet::PeerValue(kSlotHost, "mode.player1", StateNet::Field::Mode, hm) || !(hm[0] == 0 || (hm[0] == 1 && !m_state.active))) { s_waits = "the host to be in play"; return; }
    if (PortScenes::Get().OurCinematicPlaying(nullptr)) { s_waits = "a cinematic of ours to end"; return; }
    PortGame::ConvState c;
    const bool runs = PortGame::ReadConversation(c) && c.active && !c.ended && !c.ambient;
    if (runs && c.resRef != m_expectResRef) { giveUp("a conversation of our own runs"); return; }
    const int mode = EngineBridge::Get().CurrentGameMode();
    const bool modeLeft = !runs && (PortGame::IsConversationMode(mode) || PortGame::IsCinematicMode(mode));
    char d[220];
    snprintf(d, sizeof(d), "%.0f s after the host's conversation %d ended, the host in play: %s", (now - m_expectEndMs) / 1000.0, static_cast<int>(m_expectResRef),
             runs ? "our copy of it still runs here" : "no conversation here, game mode");
    COOP_EXPECT_MSG(!runs && !modeLeft, "V234.staletalk", std::string(d) + (runs ? "" : std::string(" ") + PortGame::ModeName(mode)));
    m_expectEndMs = 0;
#else
    (void)now; (void)hostTalk;
#endif
}

// ME2 v0.21.37 (me2-qa 001945: after the host's 492 ended and its ambient 494 began, the client's 494 took the world's current
// conversation slot; our copy of 492 stayed alive on entry 17's wheel, drawn, in cinematic mode, and nothing read it any more):
// the conversation object that was our copy of the host's talk, once the host has left that talk for 2 s and it is no longer the
// current one here, is ended directly (still alive, a BioConversation with the same resref, not ended). The current one is left to
// EndStaleCopyTick / PrevHostCopyTick (their own timing: a copy playing a line is never cut).
void PortTalk::DisplacedCopyTick(double now) {
    if (!m_hostCopyConv) return;
    EngineBridge& eb = EngineBridge::Get();
    if (eb.WorldEpoch() != m_hostCopyEpoch) { m_hostCopyConv = nullptr; return; }
    const bool hostStillIn = m_state.active && static_cast<int32_t>(m_state.conversationResRef) == m_hostCopyResRef;
    if (hostStillIn) { m_hostCopyLeftMs = 0; return; }
    if (!m_hostCopyLeftMs) { m_hostCopyLeftMs = now; return; }
    if (now - m_hostCopyLeftMs < 2000.0) return;
    UObject* obj = m_hostCopyConv;
    if (!eb.IsLiveObject(obj) || eb.IsPendingKill(obj) || !eb.IsA(obj, "BioConversation")) { m_hostCopyConv = nullptr; return; }
    PortGame::ConvState cur;
    if (PortGame::ReadConversation(cur) && cur.conv == obj) return;   // still the current one: the other ticks decide
    PortGame::ConvState s;
    if (!PortGame::ReadConversationObj(obj, s) || s.resRef != m_hostCopyResRef || s.ended) { m_hostCopyConv = nullptr; return; }
    std::string how;
    const bool ok = PortGame::EndStaleConversation(obj, how);
    char line[240];
    snprintf(line, sizeof(line), "PortTalk: our copy of the host's conversation %d (entry %d, pick %d, %d replies) is no longer the current one here (%d is) %.1f s after the host left it: ",
             static_cast<int>(s.resRef), static_cast<int>(s.entry), static_cast<int>(s.selected), static_cast<int>(s.replies.size()),
             static_cast<int>(cur.resRef), (now - m_hostCopyLeftMs) / 1000.0);
    Log(std::string(line) + (ok ? "ended here (" + how + ")" : "ending it FAILED (" + how + ")"));
    m_hostCopyConv = nullptr;
}

// ME2 v0.21.36 (me2-qa 001940): our copy of the host's PREVIOUS conversation while the host is already in another one (an ambient talk
// of its own): ended as the stale copy is (a wheel waiting with no pick for 1 s, 2 s after the host left it). True when it acted.
bool PortTalk::PrevHostCopyTick(double now) {
    if (!m_hostPrevResRef || !(m_state.active && m_state.conversationResRef) || static_cast<int32_t>(m_state.conversationResRef) == m_hostPrevResRef) return false;
    if (now - m_hostPrevEndMs < 2000.0) return false;
    PortGame::ConvState c;
    if (!PortGame::ReadConversation(c) || !c.active || c.ended || !c.conv || c.resRef != m_hostPrevResRef || c.replies.size() < 2 || c.selected >= 0) return false;
    std::string how;
    const bool ok = EngineBridge::Get().IsLiveObject(c.conv) && PortGame::EndStaleConversation(c.conv, how);
    char line[220];
    snprintf(line, sizeof(line), "PortTalk: our copy of the host's conversation %d still waits on a wheel (entry %d, %d replies) %.1f s after the host left it for %d: ",
             static_cast<int>(c.resRef), static_cast<int>(c.entry), static_cast<int>(c.replies.size()), (now - m_hostPrevEndMs) / 1000.0, static_cast<int>(m_state.conversationResRef));
    Log(std::string(line) + (ok ? "ended here (" + how + ")" : "ending it FAILED (" + how + ")"));
    m_hostPrevResRef = 0;   // once
    return true;
}

void PortTalk::OrphanTalkTick(double now) {
#if ME_GAME == 2
    EngineBridge& eb = EngineBridge::Get();
    // v0.21.36 (me2-qa 001939: the rule ended our boarding wheel at entry 1 while the host was still in its intro and screens: we were
    // AHEAD of the host, its 492 came later): only while the host is in play (its StateNet mode: StuckWatch Kind None)
    int32_t hm[3] = { 0, 0, 0 };
    const bool hostPlays = StateNet::PeerValue(kSlotHost, "mode.player1", StateNet::Field::Mode, hm) && (hm[0] == 0 || (hm[0] == 1 && !m_state.active));   // v0.21.40
    if (m_state.active || !eb.InMission() || !hostPlays) { m_orphanSinceMs = 0; m_hostQuietSinceMs = 0; return; }
    if (!m_hostQuietSinceMs) m_hostQuietSinceMs = now;
    PortGame::ConvState c;
    if (!PortGame::ReadConversation(c) || !c.active || c.ended || !c.conv || c.replies.size() < 2 || c.selected >= 0 ||
        (c.owner && eb.IsLiveObject(c.owner) && eb.IsA(c.owner, "SFXPointOfInterest"))) { m_orphanSinceMs = 0; return; }
    if (c.conv != m_orphanConv || c.entry != m_orphanEntry) { m_orphanConv = c.conv; m_orphanEntry = c.entry; m_orphanSinceMs = now; return; }
    if (now - m_orphanSinceMs < 15000.0 || now - m_hostQuietSinceMs < 15000.0) return;
    std::string how;
    const bool ok = eb.IsLiveObject(c.conv) && PortGame::EndStaleConversation(c.conv, how);
    char line[240];
    snprintf(line, sizeof(line), "PortTalk: conversation %d waits on a wheel here (entry %d, %d replies) for %.0f s and the host has none for %.0f s: ",
             static_cast<int>(c.resRef), static_cast<int>(c.entry), static_cast<int>(c.replies.size()), (now - m_orphanSinceMs) / 1000.0, (now - m_hostQuietSinceMs) / 1000.0);
    Log(std::string(line) + (ok ? "ended here (" + how + ")" : "ending it FAILED (" + how + ")"));
    m_orphanSinceMs = now + 30000.0;   // not again for 45 s if it stays
#else
    (void)now;
#endif
}

// v0.19.134 (the 8 Nov ME1 session's item 3, ME3 v0.18.82): the host's conversation is over (its state says no conversation), but
// ours with the same resref still runs: its next line waits for a host pick that will never come. Ended here 1 s after the host's
// ended (BioConversation.EndConversation, native in ME1 and ME2), while PortSquad waits with taking our squadmate back. Up to 60 s
// after the host's talk; a conversation of our own with another resref is never touched.
void PortTalk::EndStaleCopyTick(double now) {
    // ME2 v0.21.34 (me2-qa 001932: after the host's conversation 492 ended the client sat on a wheel and neither this tick's stale end
    // nor v0.21.33's "another one" line ran): when the host's talk state goes inactive, say what runs here
    const bool hostTalk = m_state.active && m_state.conversationResRef;
    if (m_hostTalkSeen && !hostTalk) {
        PortGame::ConvState d;
        const bool r = PortGame::ReadConversation(d);
        char line[220];
        snprintf(line, sizeof(line), "PortTalk: the host's conversation state ended (last %d); here: %s, resref %d, entry %d, pick %d, %d replies, ended %d",
                 static_cast<int>(m_lastHostResRef), r ? (d.active ? "a conversation runs" : "no active conversation") : "nothing read",
                 static_cast<int>(d.resRef), static_cast<int>(d.entry), static_cast<int>(d.selected), static_cast<int>(d.replies.size()), d.ended ? 1 : 0);
        if (m_staleLogs < 20) Log(line);
    }
    if (m_hostTalkSeen && !hostTalk) { m_leftoverFromMs = now; m_leftoverTries = 0; m_leftoverQuietMs = 0; m_leftoverOursLogged = false; }   // v0.21.39
    if (PortGame::IsMenuMode(EngineBridge::Get().CurrentGameMode())) m_lastMenuMs = now;   // v0.21.56
    if (m_hostTalkSeen && !hostTalk) { m_expectEndMs = now; m_expectResRef = static_cast<int32_t>(m_lastHostResRef); }   // v0.21.54
    m_hostTalkSeen = hostTalk;
    LeftoverTick(now, hostTalk);   // v0.21.39
    ExpectNoLeftoverTick(now, hostTalk);   // v0.21.54
    // ME2 v0.21.36 (me2-qa 001940: right after the host's 492 ended its talk state went on with 494, an ambient talk of its own, so
    // ours, still on 492's wheel, never counted as stale): the host's previous conversation, kept 60 s after it ended or changed
    {
        const int32_t cur = hostTalk ? static_cast<int32_t>(m_state.conversationResRef) : 0;
        if (m_hostCurResRef && cur != m_hostCurResRef) { m_hostPrevResRef = m_hostCurResRef; m_hostPrevEndMs = now; }
        m_hostCurResRef = cur;
        if (m_hostPrevResRef && now - m_hostPrevEndMs > 60000.0) m_hostPrevResRef = 0;
    }
    OrphanTalkTick(now);
    if (PrevHostCopyTick(now)) return;
    DisplacedCopyTick(now);   // v0.21.37
    if (m_state.active && m_state.conversationResRef) {
        m_lastHostResRef = m_state.conversationResRef;
        m_lastHostTalkMs = now;
        m_otherLogged = false;   // v0.21.33
        m_staleDiag = 0;   // v0.21.38
        m_staleWheelSinceMs = 0;
        {   // v0.21.37: our copy of the host's conversation, as an object (it can be pushed out of the world's current slot later)
            PortGame::ConvState cur;
            if (PortGame::ReadConversation(cur) && cur.active && cur.conv && cur.resRef == static_cast<int32_t>(m_state.conversationResRef)) {
                m_hostCopyConv = cur.conv;
                m_hostCopyResRef = cur.resRef;
                m_hostCopyEpoch = EngineBridge::Get().WorldEpoch();
                m_hostCopyLeftMs = 0;
            }
        }
        m_staleSinceMs = 0;
        m_staleEntry = m_staleSelected = -2;
        return;
    }
    if (!m_lastHostResRef || now - m_lastHostTalkMs > 60000.0) { m_staleSinceMs = 0; m_lastHostResRef = 0; return; }
    PortGame::ConvState c;
    const bool read = PortGame::ReadConversation(c);
    if (m_staleDiag < 6 && now - m_staleDiagMs >= 1000.0) {   // v0.21.38: the first seconds after the host's end, once a second
        ++m_staleDiag;
        m_staleDiagMs = now;
        char d[240];
        snprintf(d, sizeof(d), "PortTalk: stale check %.1f s after the host's %d ended: %s, ours %d at entry %d, pick %d, %d replies, ended %d; still %.1f s, wheel waiting %.1f s",
                 (now - m_lastHostTalkMs) / 1000.0, static_cast<int>(m_lastHostResRef), read ? (c.active ? "read" : "not active") : "nothing read",
                 static_cast<int>(c.resRef), static_cast<int>(c.entry), static_cast<int>(c.selected), static_cast<int>(c.replies.size()), c.ended ? 1 : 0,
                 m_staleMovedMs > 0 ? (now - m_staleMovedMs) / 1000.0 : -1.0, m_staleWheelSinceMs > 0 ? (now - m_staleWheelSinceMs) / 1000.0 : 0.0);
        Log(d);
    }
    // ME2 v0.21.33 (me2-qa 001925: after the host's conversation 492 ended at 03:33:40, the client sat on a 4-reply wheel to the end
    // of the run, StuckWatch "STUCK cinematic ... host: none", and this tick logged nothing): what runs here when the host's talk is
    // over and it isn't the host's copy, once per host talk, 2 s after the host's ended
    if (read && c.active && !c.ended && c.resRef != m_lastHostResRef && !m_otherLogged && now - m_lastHostTalkMs > 2000.0) {
        m_otherLogged = true;
        char line[200];
        snprintf(line, sizeof(line), "PortTalk: the host's conversation %d ended; ours here is another one: %d at entry %d, pick %d, %d replies (a conversation of our own: not ended by us)",
                 static_cast<int>(m_lastHostResRef), static_cast<int>(c.resRef), static_cast<int>(c.entry), static_cast<int>(c.selected), static_cast<int>(c.replies.size()));
        Log(line);
    }
    if (!read || !c.active || c.ended || c.resRef != m_lastHostResRef) { m_staleSinceMs = 0; m_staleEntry = m_staleSelected = -2; return; }
    if (m_staleSinceMs <= 0) m_staleSinceMs = now;
    // ME1 v0.21.52 (23 Nov, B8: forced 1.0 s after the host's end while our copy still played its last line into Opold's shop,
    // the game crashed 0.2 s later): our copy is ended only once it stands still. A wheel with no pick of ours waits for a pick
    // that won't come (1 s, as before); a copy that took a pick or plays a line ends itself, so it gets 4 s / 10 s of standing
    // still first.
    if (c.entry != m_staleEntry || c.selected != m_staleSelected) { m_staleEntry = c.entry; m_staleSelected = c.selected; m_staleMovedMs = now; }
    const bool waitingWheel = c.replies.size() >= 2 && c.selected < 0;
    const double stillFor = waitingWheel ? 1000.0 : (c.selected >= 0 ? 10000.0 : 4000.0);
    // ME2 v0.21.38 (me2-qa 001955 and every BlbGtl run since 001925: the host had no conversation for 49 s, ours sat on 492's entry-17
    // wheel, and this end never ran): a wheel waiting with no pick counts on its own (2 s in a row, 2 s after the host's end), whatever
    // the entry reads meanwhile; and the first seconds after the host's end are logged once a second, so a miss says why
    if (waitingWheel) { if (m_staleWheelSinceMs <= 0) m_staleWheelSinceMs = now; } else m_staleWheelSinceMs = 0;
    const bool wheelLong = waitingWheel && now - m_staleWheelSinceMs >= 2000.0 && now - m_lastHostTalkMs >= 2000.0;
    if (now - m_lastHostTalkMs < 1000.0) return;   // the host's end may be a beat ahead of our last line
    if (!wheelLong && now - m_staleMovedMs < stillFor) return;
    std::string how;
    const bool ok = c.conv && EngineBridge::Get().IsLiveObject(c.conv) && PortGame::EndStaleConversation(c.conv, how);
    if (m_staleLogs < 20) {
        ++m_staleLogs;
        char line[200];
        snprintf(line, sizeof(line), " runs %.1f s after the host's ended (at entry %d, pick %d, %d replies, still %.1f s): ", (now - m_lastHostTalkMs) / 1000.0,
                 c.entry, c.selected, static_cast<int>(c.replies.size()), (now - m_staleMovedMs) / 1000.0);
        Log("PortTalk: our copy of the host's conversation " + std::to_string(c.resRef) + line + (ok ? "ended here (" + how + ")" : "ending it FAILED (" + how + ")"));
    }
    // ME1 v0.21.9 (A5: the host's pick #7 waited 90 s, "never matched our conversation"): that talk's picks go with it
    const size_t before = m_pending.size();
    m_pending.erase(std::remove_if(m_pending.begin(), m_pending.end(), [&](const Pending& pd) { return pd.p.conversationResRef == c.resRef; }), m_pending.end());
    if (m_pending.size() != before) Log("PortTalk: " + std::to_string(before - m_pending.size()) + " host pick(s) for the ended conversation " + std::to_string(c.resRef) + " dropped");
    m_lastHostResRef = 0;   // once per host talk
    m_staleSinceMs = 0;
}

void PortTalk::ClientTick(double now) {
    ClientVoteTick();
    CatchUpTick(now);   // v0.19.68b (ME2)
    EndStaleCopyTick(now);   // v0.19.134
    const uint32_t swallowed = PortHooks::g_swallowedPicks.load();
    if (swallowed != m_swallowedSeen && now - m_swallowLogMs > 3000.0) {
        m_swallowLogMs = now;
        Log("PortTalk: " + std::to_string(swallowed - m_swallowedSeen) + " wheel pick(s) of ours swallowed: the host picks the replies");
        GameState::Get().SetStatus("The host picks the replies in co-op; yours follow the host's.");
        m_swallowedSeen = swallowed;
    }
    while (!m_pending.empty() && now - m_pending.front().atMs > kPendingTtlMs) {
        const auto& p = m_pending.front().p;
        Log("PortTalk: the host's pick #" + std::to_string(p.seq) + " (entry " + std::to_string(p.entry) + ") never matched our conversation; dropped");
        m_pending.pop_front();
    }
    // An interrupt is for one line: one our window doesn't open for within 10 s belongs to a line we're past.
    for (auto it = m_pending.begin(); it != m_pending.end();) {
        if (it->p.kind == 1 && now - it->atMs > 10000.0) {
            Log("PortTalk: the host's interrupt #" + std::to_string(it->p.seq) + " found no open window here within 10 s; dropped");
            it = m_pending.erase(it);
        } else ++it;
    }
    // v0.19.8 (WORKLIST_2026-10-26c E3.3, runs 000338/000340: after each host hub talk "the host's pick #1 ... never
    // matched our conversation; dropped" 90 s later): a pick of a conversation that doesn't play here within 8 s (the
    // host's hub talks play only on the host) is dropped then, once per conversation in the log.
    PortGame::ConvState c;
    const bool haveConv = PortGame::ReadConversation(c);
    if (haveConv && c.active && !c.ended && c.replies.size() >= 2) PortKismet::Get().NoteWheelConversation(c.conv);   // v0.20.51
    for (auto it = m_pending.begin(); it != m_pending.end();) {
        if (haveConv && it->p.conversationResRef == c.resRef) it->seen = true;
        if (!it->seen && it->p.kind != 1 && now - it->atMs > 8000.0) {
            if (it->p.conversationResRef != m_notHereResRef) {
                m_notHereResRef = it->p.conversationResRef;
                Log("PortTalk: the host's conversation " + std::to_string(it->p.conversationResRef) +
                    " doesn't play here (a talk of the host's own); its picks are dropped" +
                    (haveConv && c.active ? " (ours now: resref " + std::to_string(c.resRef) + ", entry " + std::to_string(c.entry) + (c.ended ? ", ended" : "") + ")" : std::string(" (none of ours runs)")));
            }
            it = m_pending.erase(it);
        } else ++it;
    }
    if (m_pending.empty() || !haveConv) return;
    // ME2 interrupts: taken here as soon as our own window for that conversation opens (the timing differs by a beat).
    bool iEnabled = false, iActivated = false;
    int iType = 0;
    if (PortGame::ReadInterrupt(c.conv, iEnabled, iActivated, iType) && iEnabled && !iActivated) {
        for (auto it = m_pending.begin(); it != m_pending.end(); ++it) {
            if (it->p.kind != 1 || it->p.conversationResRef != c.resRef) continue;
            const bool ok = PortGame::TakeInterrupt(c.conv);
            Log("PortTalk: took the host's interrupt (type " + std::to_string(it->p.reply) + ", ours " + std::to_string(iType) + ") at entry " +
                std::to_string(c.entry) + ": " + (ok ? "SelectInterruption OK" : "SelectInterruption REFUSED"));
            ++m_applied;
            m_pending.erase(it);
            return;
        }
    }
    if (c.replies.empty() || c.selected >= 0) return;
    if (now < m_dropPicksUntilMs) {   // v0.20.51: the 5 Nov crash 1 s after such a pick (Gianna's talk, MassEffect1.exe+0xc856f6)
        Log("PortTalk: " + std::to_string(m_pending.size()) + " host pick(s) came after our squadmate was given back: not played on our wheel");
        m_pending.clear();
        return;
    }
    for (auto it = m_pending.begin(); it != m_pending.end(); ++it) {
        const DialogueChoicePacket& p = it->p;
        if (p.kind == 1 || p.conversationResRef != c.resRef || p.entry != c.entry) continue;
        int32_t pos = p.reply;
        std::string how;
        if (p.kind == 2) {   // the host's node, wherever our wheel lists it (its position if our wheel lacks it)
            const int32_t want = p.reply & 0xFFFF;
            pos = p.reply >> 16;
            const auto f = std::find(c.replies.begin(), c.replies.end(), want);
            if (f != c.replies.end()) {
                const int32_t ours = static_cast<int32_t>(f - c.replies.begin());
                how = " (node " + std::to_string(want) + (ours == pos ? "" : ", the host's position " + std::to_string(pos)) + ")";
                pos = ours;
            } else {
                how = " (node " + std::to_string(want) + " is not on our wheel; the host's position)";
            }
        }
        const bool ok = PortGame::ChooseReply(c.conv, pos);
        Log("PortTalk: answered our wheel at entry " + std::to_string(c.entry) + " with the host's reply " + std::to_string(pos) + how + ": " +
            (ok ? "QueueReply OK" : "QueueReply REFUSED"));
        ++m_applied;
        m_pending.erase(it);
        return;
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Voting
// ---------------------------------------------------------------------------------------------------------------
bool PortTalk::VotingOn() const {
    if (NetManager::Get().IsClient()) return m_state.voteSeconds > 0;   // the host's setting decides (ME3 v0.11.0)
    return GameState::Get().Settings().dialogueVoting.load();
}

// Plain 1-6 while our own game is in conversation mode (our copy of the conversation runs; our wheel picks are
// swallowed anyway); elsewhere plain digits are the games' power/hotbar keys, so Ctrl+1..6, as for a digit a mod key uses.
unsigned PortTalk::PlainVoteDigits() const {
    if (!PortGame::IsConversationMode(EngineBridge::Get().CurrentGameMode())) return 0;
    return 0x3Fu & ~Config::PlainDigitClashes();
}

bool PortTalk::OpenVote(int32_t& resRef, int32_t& entry) const {
    if (m_voteEntry < 0 || m_voteDone || !m_state.voteOpen) return false;
    resRef = m_voteResRef;
    entry = m_voteEntry;
    return true;
}

void PortTalk::HandleVote(uint8_t slot, const DialogueVotePacket& p) {
    if (!NetManager::Get().IsHost() || slot == 0 || slot >= kMaxPlayers || !VotingOn()) return;
    if (p.conversationResRef != m_voteResRef || p.entry != m_voteEntry || m_voteEntry < 0 || m_voteDone) {
        Log("PortTalk: Player " + std::to_string(slot + 1) + "'s vote came for another wheel; ignored");
        return;
    }
    if (p.reply >= m_voteCount || !(m_voteMask & (1u << p.reply))) return;
    m_votes[slot] = p.reply;
    Log("PortTalk: Player " + std::to_string(slot + 1) + " votes for reply " + std::to_string(p.reply + 1) + " (" + SafeString(m_voteText[p.reply]) + ")");
}

// v0.21.12 (A6): open the host's Investigate submenu as a click on the wheel's Investigate position would (the handler's own
// SelectConversationEntry at the position whose m_aReplyLocations is category 5; the `wheel 3` probe in 001274 opened it so)
// v0.21.32: leave the host's Investigate submenu as a click on its Return slot would (m_aInvestigateLocations[0] is Return's wheel
// position; the `wheel 0` probe in 001269/001274 went back so)
std::string PortTalk::LeaveInvestigateSubMenu(double now) {
#if ME_GAME == 1
    UObject* h = HostConvHandler(now);
    if (!h) return "the host's wheel handler isn't found; the host decides";
    if (!(Field<uint32_t>(h, Sdk::ConvHandler_Flags) & Sdk::ConvHandler_bInvestigateSubMenu)) return "the submenu is closed already";
    const int32_t pos = Field<int32_t>(h, Sdk::ConvHandler_InvestigateLocations);
    if (pos < 0 || pos > 5) return "no Return position on the host's wheel; the host decides";
    Sdk::Parms::SelectConversationEntry p{ static_cast<uint8_t>(pos), {}, 0 };
    const bool called = EngineBridge::Get().Call(h, "SelectConversationEntry", "BioSFHandler_Conversation", &p);
    const bool open = (Field<uint32_t>(h, Sdk::ConvHandler_Flags) & Sdk::ConvHandler_bInvestigateSubMenu) != 0;
    return std::string(called ? "SelectConversationEntry at wheel position " + std::to_string(pos) + " returned " + std::to_string(p.ReturnValue) : "SelectConversationEntry FAILED") +
           (open ? "; the submenu did NOT close" : "; back at the top level");
#else
    (void)now;
    return "no submenu in this game";
#endif
}

std::string PortTalk::OpenInvestigateSubMenu(double now) {
#if ME_GAME == 1
    UObject* h = HostConvHandler(now);
    if (!h) return "the host's wheel handler isn't found; the host decides";
    if (Field<uint32_t>(h, Sdk::ConvHandler_Flags) & Sdk::ConvHandler_bInvestigateSubMenu) return "the submenu is open already";
    int pos = -1;
    for (int i = 0; i < 6 && pos < 0; ++i)
        if (Field<int32_t>(h, Sdk::ConvHandler_ReplyLocations + 4 * i) == Sdk::ReplyCategory_Investigate) pos = i;
    if (pos < 0) return "no Investigate position on the host's wheel; the host decides";
    Sdk::Parms::SelectConversationEntry p{ static_cast<uint8_t>(pos), {}, 0 };
    const bool called = EngineBridge::Get().Call(h, "SelectConversationEntry", "BioSFHandler_Conversation", &p);
    const bool open = (Field<uint32_t>(h, Sdk::ConvHandler_Flags) & Sdk::ConvHandler_bInvestigateSubMenu) != 0;
    return std::string(called ? "SelectConversationEntry at wheel position " + std::to_string(pos) + " returned " + std::to_string(p.ReturnValue) : "SelectConversationEntry FAILED") +
           (open ? "; the submenu is open" : "; the submenu did NOT open");
#else
    (void)now;
    return "no submenu in this game";
#endif
}

void PortTalk::HostVoteTick(const PortGame::ConvState* c, double now) {
    NetManager& net = NetManager::Get();
    const auto& set = GameState::Get().Settings();
    const bool on = VotingOn();
    DialogueStatePacket p{};
    if (on) p.voteSeconds = static_cast<uint8_t>(std::max(1, std::min(set.voteSeconds.load(), 60)));
    // v0.21.40 (me2-qa 001969-001971: the host's ambient 494, BlbGtl Tripping_the_hubs, counted as its conversation: the clients' clean-ups
    // and the borrow waited for it): an ambient conversation isn't the host's talk
    const bool live = c && c->active && !c->ended && !c->ambient;
    const bool wheel = live && c->replies.size() >= 2 && c->selected < 0 && WheelShown(c->conv);
    if (live) {
        p.active = 1;
        p.conversationResRef = c->resRef;
        p.currentEntry = c->entry;
    }
    if (wheel) {
        // v0.20.134 (ME1): the host's wheel level (its Investigate submenu open or not); a change is a new wheel for the vote
        int sub = 0;
#if ME_GAME == 1
        if (UObject* h = HostConvHandler(now)) {
            sub = (Field<uint32_t>(h, Sdk::ConvHandler_Flags) & Sdk::ConvHandler_bInvestigateSubMenu) ? 1 : 0;
            m_handlerMisses = 0;
        } else {
            // v0.20.136 (001269: the first scan, 0.1 s after the wheel showed, missed it): a missing handler keeps this wheel's
            // level, and is logged only after three scans (1 s apart) in a row found none
            const bool same = c->resRef == m_voteResRef && c->entry == m_voteEntry && m_voteEntry >= 0;
            sub = same && m_voteSub > 0 ? m_voteSub : 0;
            if (now >= m_handlerMissCountMs) { m_handlerMissCountMs = now + 1000.0; ++m_handlerMisses; }
            if (m_handlerMisses >= 3 && !m_handlerMissLogged) {
                m_handlerMissLogged = true;
                Log("PortTalk: the host's wheel handler isn't found (3 s); votes take the wheel's top level");
            }
        }
#endif
        if (c->resRef != m_voteResRef || c->entry != m_voteEntry || sub != m_voteSub) {   // a new wheel: its lines, once
            const bool levelOnly = c->resRef == m_voteResRef && c->entry == m_voteEntry && m_voteEntry >= 0;
            m_voteResRef = c->resRef;
            m_voteEntry = c->entry;
            m_voteSub = sub;
            // v0.20.136 (001269: the kept time closed the submenu's vote 2 s after it opened): a new level is a new vote, its full time
            m_voteStartMs = now;
            m_voteDone = false;
            for (int& v : m_votes) v = -1;
            m_voteCount = static_cast<uint8_t>(std::min<size_t>(c->replies.size(), kMaxDialogueReplies));
            m_voteMask = 0;
            int inv = 0;
            const uint16_t shown = WheelLevelMask(c->conv, m_voteCount, sub, inv, m_voteInvEntry);
            std::string lines = sub ? "[the host's Investigate submenu] " : "";
            for (uint8_t i = 0; i < m_voteCount; ++i) {
                if (!(shown & (1u << i))) {   // not on the host's wheel now: its text isn't sent, it can't be voted for
                    m_voteText[i][0] = '\0';
                    lines += std::string(i ? " | " : "") + std::to_string(i + 1) + (sub ? " (not in the submenu)" : " (under Investigate)");
                    continue;
                }
                if (static_cast<int>(i) == m_voteInvEntry) {   // v0.21.12 (A6): the submenu's own entry
                    CopyToField(m_voteText[i], "Investigate");
                    m_voteMask |= static_cast<uint16_t>(1u << i);
                    lines += std::string(i ? " | " : "") + std::to_string(i + 1) + " Investigate (opens the submenu, " + std::to_string(inv) + " questions)";
                    continue;
                }
                CopyToField(m_voteText[i], ReplyLabel(c->conv, i));
                // A reply with the same text as an earlier one shows once on the wheel (ME2 Kelly: "Are you okay?" twice,
                // run 000095): only the first can be voted for.
                bool same = false;
                for (uint8_t k = 0; k < i && !same; ++k) same = strcmp(m_voteText[k], m_voteText[i]) == 0;
                const bool greyed = ReplyGreyed(c->conv, i);
                if (!greyed && !same) m_voteMask |= static_cast<uint16_t>(1u << i);
                lines += std::string(i ? " | " : "") + std::to_string(i + 1) + (greyed ? " (greyed) " : same ? " (repeat) " : " ") + m_voteText[i];
            }
            // v0.21.32 (the 17 Nov session's A6/B1: "after investigating there is no Return entry in the vote box"): in the host's
            // Investigate submenu the box gets a "Return" entry after the replies; a vote for it takes the host's wheel back out
            m_voteReturnEntry = -1;
#if ME_GAME == 1
            if (sub && m_voteCount < kMaxDialogueReplies) {
                m_voteReturnEntry = m_voteCount;
                CopyToField(m_voteText[m_voteCount], "Return");
                m_voteMask |= static_cast<uint16_t>(1u << m_voteCount);
                lines += std::string(m_voteCount ? " | " : "") + std::to_string(m_voteCount + 1) + " Return (back to the top level)";
                ++m_voteCount;
            }
#endif
            m_voteLines = lines;
            if (!levelOnly) {   // v0.20.134: who watches this talk was decided for its wheel already
                m_voteUnwatched = false;
#if ME_GAME == 1
                // v0.20.31/v0.20.32 (ME1 WORKLIST_2026-11-03 F4): in a hub the vote waits until PortScenes knows who watches the talk
                m_voteDeciding = !EngineBridge::Get().InMission();
                m_voteUnwatched = m_voteDeciding;
#endif
            }
            if (on && !m_voteDeciding && net.ConnectedClientCount() > 0)
                Log("PortTalk: vote " + std::string(levelOnly ? "open again (the host's wheel changed level)" : "open") + " on conversation " + std::to_string(c->resRef) + " entry " + std::to_string(c->entry) + " (" +
                    std::to_string(p.voteSeconds) + " s; the host can pick any time): " + lines);
        }
#if ME_GAME == 1
        if (m_voteDeciding) {
            // 1 sent: the vote opens now (its time from now); 0 nobody: no vote; -1 still deciding; -2 no hub talk known (a talk
            // started some other way): a vote, once the poll has had 1 s to see one
            const int st = PortScenes::Get().HostHubTalkState(now);
            const bool open = st == 1 || (st == -2 && now - m_voteStartMs > 1000.0);
            if (open || st == 0) {
                m_voteDeciding = false;
                m_voteUnwatched = !open;
                const std::string what = "conversation " + std::to_string(c->resRef) + " entry " + std::to_string(c->entry);
                if (open) {
                    const double waited = now - m_voteStartMs;
                    m_voteStartMs = now;
                    if (on && net.ConnectedClientCount() > 0)
                        Log("PortTalk: vote open on " + what + " (" + std::to_string(p.voteSeconds) + " s, after " + std::to_string(static_cast<int>(waited)) +
                            " ms deciding who watches; the host can pick any time): " + m_voteLines);
                } else if (on && net.ConnectedClientCount() > 0) {
                    Log("PortTalk: no vote on " + what + ": a hub talk of ours no player watches");
                }
            }
        }
#endif
        p.numReplies = m_voteCount;
        for (uint8_t i = 0; i < m_voteCount; ++i) memcpy(p.replies[i], m_voteText[i], sizeof(p.replies[i]));
        if (on && !m_voteUnwatched && !m_voteDone && m_voteMask) {
            const double left = set.voteSeconds.load() - (now - m_voteStartMs) / 1000.0;
            if (left > 0.0) {
                p.voteOpen = 1;
                p.voteMask = m_voteMask;
                p.voteSecondsLeft = static_cast<uint8_t>(std::max(0.0, std::min(255.0, std::ceil(left))));
            } else {
                m_voteDone = true;
                int counts[kMaxDialogueReplies] = {};
                int voters = 0;
                for (uint8_t s = 1; s < kMaxPlayers; ++s)
                    if (m_votes[s] >= 0 && m_votes[s] < m_voteCount && net.IsSlotReady(s)) { ++counts[m_votes[s]]; ++voters; }
                int best = -1, bestCount = 0;
                bool tie = false;
                for (int i = 0; i < kMaxDialogueReplies; ++i) {
                    if (counts[i] > bestCount) { best = i; bestCount = counts[i]; tie = false; }
                    else if (counts[i] == bestCount && bestCount > 0) tie = true;
                }
                if (best < 0 || tie) {
                    Log("PortTalk: vote closed: " + std::string(voters ? "tie" : "no votes") + "; the host decides");
                } else if (best == m_voteReturnEntry) {
                    // v0.21.32: the box's Return entry won: the host's wheel leaves its submenu (its own click at the Return slot)
                    const std::string how = LeaveInvestigateSubMenu(now);
                    Log("PortTalk: vote closed: Return (" + std::to_string(bestCount) + " of " + std::to_string(voters) + " votes): " + how);
                } else if (best == m_voteInvEntry) {
                    // v0.21.12 (A6): the box's Investigate entry won: the host's wheel opens its submenu (its own click at the
                    // Investigate position), and the submenu's level opens a new vote
                    const std::string how = OpenInvestigateSubMenu(now);
                    Log("PortTalk: vote closed: Investigate (" + std::to_string(bestCount) + " of " + std::to_string(voters) + " votes): " + how);
                } else {
                    // v0.20.51 (user decision 5 Nov: votes as close to ME3's as can be): as ME3's WorldSync::VoteTick, the voted reply
                    // is queued and the wheel moved on with SkipNode, so it plays at once (a queued reply alone waited for the host's
                    // own click, which then won); only while the wheel is still open (the host can pick any time before)
                    const bool ok = PortGame::ChooseReply(c->conv, best);
                    Sdk::Parms::BoolReturn sk{ 0 };
                    if (ok) EngineBridge::Get().Call(c->conv, "SkipNode", "BioConversation", &sk);
                    Log("PortTalk: vote closed: reply " + std::to_string(best + 1) + " (" + SafeString(m_voteText[best]) + ", " + std::to_string(bestCount) +
                        " of " + std::to_string(voters) + " votes) " + (ok ? (sk.ReturnValue ? "picked on the host's wheel" : "queued (SkipNode refused)") : "REFUSED by the wheel"));
                }
            }
        }
    } else if (!live || c->resRef != m_voteResRef || c->entry != m_voteEntry) {
        m_voteEntry = -1;
    }
    if (memcmp(&p, &m_state, sizeof(p)) != 0) {
        m_state = p;
        if (net.ConnectedClientCount() > 0) net.Broadcast(CH_WORLD, p, true);
    }
}

void PortTalk::ClientVoteTick() {
    const DialogueStatePacket& d = m_state;
    if (!VotingOn() || !d.active || d.numReplies < 2 || !d.voteOpen) { m_voteKeysDown = 0; return; }
    // ME1 v0.21.204 (E2447-1, 002447): the Investigate submenu keeps the conversation and the entry, only the mask changes; the host
    // clears every vote then, so ours goes too (it stayed highlighted on the submenu's first line)
    if (d.conversationResRef != m_myVoteResRef || d.currentEntry != m_myVoteEntry || d.voteMask != m_myVoteMask) {
        if (m_myVote >= 0 && d.conversationResRef == m_myVoteResRef && d.currentEntry == m_myVoteEntry)
            Log("PortTalk: the host's wheel changed level; our vote for reply " + std::to_string(m_myVote + 1) + " is cleared");
        m_myVote = -1;
        m_myVoteResRef = d.conversationResRef;
        m_myVoteEntry = d.currentEntry;
        m_myVoteMask = d.voteMask;
    }
    uint32_t down = 0;
    const unsigned plain = PlainVoteDigits();
    for (int i = 0; i < d.numReplies && i < kMaxVoteKeys; ++i) {   // protocol 502: keys 1-9 (up to 16 replies come)
        if (!(d.voteMask & (1u << i))) continue;
        const uint32_t digit = static_cast<uint32_t>('1' + i);
        const bool pad = i < 6 && PortPad::Down(PortPad::kVote[i]);   // v0.20.66 (D1): Back + A/B/X/Y/Left/Right
        if (pad || Gamepad::KeyDown(digit | kKeyCtrl) || ((plain & (1u << i)) && Gamepad::KeyDown(digit))) down |= 1u << i;
    }
    const uint32_t pressed = down & ~m_voteKeysDown;
    m_voteKeysDown = down;
    for (int i = 0; i < kMaxDialogueReplies; ++i) {
        if (!(pressed & (1u << i))) continue;
        SendMyVote(i, nullptr);
        break;
    }
    // v0.20.8 (ME1 WORKLIST_2026-10-31 item 1): the probe's armed vote goes out at the first open vote it sees
    if (m_armedVote >= 0 && m_myVote < 0) {
        const int i = m_armedVote;
        m_armedVote = -1;
        if (!SendMyVote(i, "armed by the probe"))
            Log("PortTalk: the armed vote for reply " + std::to_string(i + 1) + " can't be cast on this wheel (" + std::to_string(d.numReplies) +
                " replies, open mask " + std::to_string(d.voteMask) + "); disarmed");
    }
}

bool PortTalk::SendMyVote(int i, const char* how) {
    const DialogueStatePacket& d = m_state;
    if (i < 0 || i >= d.numReplies || i >= kMaxDialogueReplies || !(d.voteMask & (1u << i))) return false;
    DialogueVotePacket v{};
    v.reply = static_cast<uint8_t>(i);
    v.conversationResRef = d.conversationResRef;
    v.entry = d.currentEntry;
    NetManager::Get().SendToHost(CH_WORLD, v, true);
    m_myVote = i;
    m_myVoteResRef = d.conversationResRef;   // the wheel it was for (the probe can vote before our tick has seen this wheel)
    m_myVoteEntry = d.currentEntry;
    m_myVoteMask = d.voteMask;
    Log("PortTalk: we vote for reply " + std::to_string(i + 1) + " (" + SafeString(d.replies[i]) + ")" + (how ? std::string(", ") + how : std::string()));
    return true;
}

std::string PortTalk::ClientProbeVote(int reply, bool arm) {
    NetManager& net = NetManager::Get();
    if (!net.IsClient() || !net.IsHandshaken()) return "not a connected client";
    if (reply < 1 || reply > kMaxDialogueReplies) return "reply not 1.." + std::to_string(kMaxDialogueReplies);
    // v0.20.10 (ME1 QA 000488): the host's voting setting arrives with its first dialogue state, so before any
    // conversation it is unknown here: an arm is kept (the vote tick sends it only once voting is on and a vote is open).
    if (m_stateMs <= 0) {
        if (!arm) return "no vote open now (no conversation from the host yet; use `arm` to vote at the next one)";
        m_armedVote = reply - 1;
        return "armed for reply " + std::to_string(reply) + " (sent at the next vote that opens; the host's voting setting isn't known yet)";
    }
    if (!VotingOn()) return "voting is off (setting dialogueVoting)";
    const DialogueStatePacket& d = m_state;
    const bool open = d.active && d.numReplies >= 2 && d.voteOpen;
    if (!arm) {
        if (!open) return "no vote open now (use `arm` to vote at the next one)";
        if (!SendMyVote(reply - 1, "by the probe")) return "reply " + std::to_string(reply) + " isn't open on this wheel (" + std::to_string(d.numReplies) + " replies)";
        return "voted";
    }
    // armed: if a vote is open and we haven't voted on it, it goes out at the next tick; otherwise at the next wheel
    m_armedVote = reply - 1;
    return std::string("armed for reply ") + std::to_string(reply) + (open && m_myVote < 0 ? " (a vote is open: it goes now)" : " (sent at the next vote that opens)");
}

void PortTalk::FillSnapshot(GameSnapshot& s) const {
    s.voteLines.clear();
    s.voteSecondsLeft = -1.0f;
    s.myVote = -1;
    if (!VotingOn()) return;
    NetManager& net = NetManager::Get();
    if (net.IsClient()) {
        const DialogueStatePacket& d = m_state;
        if (!d.active || d.numReplies < 2 || !d.voteOpen) return;
        const unsigned plain = PlainVoteDigits();
        for (int i = 0; i < d.numReplies && i < kMaxVoteKeys; ++i) {   // only replies a key reaches
            if (!(d.voteMask & (1u << i))) continue;
            if (i == m_myVote) s.myVote = static_cast<int>(s.voteLines.size());   // the highlighted line
            const std::string padName = i < 6 && Gamepad::Get().Connected() ? std::string(" / ") + PortPad::kVoteName[i] : std::string();   // v0.20.66
            s.voteLines.push_back(std::string((plain & (1u << i)) ? "" : "Ctrl+") + std::to_string(i + 1) + padName + "   " + SafeString(d.replies[i]));
        }
        s.voteSecondsLeft = static_cast<float>(std::max(0.0, d.voteSecondsLeft - (EngineBridge::NowMs() - m_stateMs) / 1000.0));
        return;
    }
    if (m_voteEntry < 0 || !net.IsHost()) return;
    for (uint8_t p = 1; p < kMaxPlayers; ++p)
        if (m_votes[p] >= 0 && m_votes[p] < m_voteCount)
            s.voteLines.push_back(PortSquad::Get().PlayerName(p) + ": " + SafeString(m_voteText[m_votes[p]]));
    if (!m_voteDone && m_state.voteOpen)
        s.voteSecondsLeft = static_cast<float>(std::max(0.0, GameState::Get().Settings().voteSeconds.load() - (EngineBridge::NowMs() - m_voteStartMs) / 1000.0));
}

void PortTalk::ProbeEndStale() {
    PortGame::ConvState c;
    if (!PortGame::ReadConversation(c) || !c.active || !c.conv) { Log("PortTalk: cooptalk endstale: no conversation runs here"); return; }
    std::string how;
    const bool ok = EngineBridge::Get().IsLiveObject(c.conv) && PortGame::EndStaleConversation(c.conv, how);
    PortGame::ConvState after;
    const bool still = PortGame::ReadConversation(after) && after.active && after.conv == c.conv;
    Log("PortTalk: cooptalk endstale: conversation " + std::to_string(c.resRef) + " at entry " + std::to_string(c.entry) + ", pick " + std::to_string(c.selected) +
        ", " + std::to_string(c.replies.size()) + " replies: " + (ok ? "ended" : "not ended") + " (" + how + "); the world's current conversation " +
        (still ? "is still it" : "is clear"));
}

void PortTalk::ProbeInfo() {
    PortGame::ConvState c;
    const std::string vote = std::string("; voting ") + (VotingOn() ? "on" : "off") + (m_state.voteOpen ? ", a vote open (" +
        std::to_string(m_state.voteSecondsLeft) + " s left)" : "");
    if (!PortGame::ReadConversation(c)) { Log("PortTalk: no conversation; " + std::to_string(m_pending.size()) + " host pick(s) waiting" + vote); return; }
    std::string replies;
    for (size_t i = 0; i < c.replies.size(); ++i) replies += (i ? "," : "") + std::to_string(c.replies[i]);
    Log("PortTalk: conversation " + EngineBridge::Get().FullPath(c.conv, 4) + " resref " + std::to_string(c.resRef) + ", entry " +
        std::to_string(c.entry) + ", selected " + std::to_string(c.selected) + ", reply " + std::to_string(c.reply) + ", wheel [" + replies +
        "], game mode " + PortGame::ModeName(EngineBridge::Get().CurrentGameMode()) + "; " + std::to_string(m_pending.size()) +
        " host pick(s) waiting, " + std::to_string(m_applied) + " applied, wheel block " + (PortHooks::g_blockWheel.load() ? "on" : "off") + vote);
}

namespace PortGame {   // ME1 v0.21.52: see PortGame.hpp
static EndStaleConversationFn s_endStaleConv = nullptr;
void RegisterEndStaleConversation(EndStaleConversationFn fn) { s_endStaleConv = fn; }
bool EndStaleConversation(UObject* conv, std::string& how) {
    if (s_endStaleConv) return s_endStaleConv(conv, how);
    how = "BioConversation.EndConversation";
    return conv && EngineBridge::Get().Call(conv, "EndConversation", "BioConversation", nullptr);
}
static ReadConversationObjFn s_readConvObj = nullptr;   // ME2 v0.21.37
void RegisterReadConversationObj(ReadConversationObjFn fn) { s_readConvObj = fn; }
bool ReadConversationObj(UObject* conv, ConvState& out) { return s_readConvObj && conv && s_readConvObj(conv, out); }
static ClearConversationLeftoversFn s_clearLeftovers = nullptr;   // ME2 v0.21.39
void RegisterClearConversationLeftovers(ClearConversationLeftoversFn fn) { s_clearLeftovers = fn; }
bool ClearConversationLeftovers(std::string& how) { return s_clearLeftovers && s_clearLeftovers(how); }
} // namespace PortGame

} // namespace ME3Coop
