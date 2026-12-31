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
#include "Util/VoteTally.hpp"
#include "GameState.hpp"
#include "EngineBridge.hpp"
#include "Gamepad.hpp"
#include "PortGame.hpp"
#include "PortHooks.hpp"
#include "PortPad.hpp"
#include "PortBorrow.hpp"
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
        if (!m_state.active || m_state.conversationResRef != m_trailResRef) m_trailBase += static_cast<int64_t>(m_hostTrail.size());   // v0.21.414: both cleared below
        if (!m_state.active) { m_trailResRef = 0; m_hostTrail.clear(); m_hostTalkSinceRes = 0; m_hostTalkSinceMs = 0; }
        else {
            if (m_state.conversationResRef != m_hostTalkSinceRes) { m_hostTalkSinceRes = m_state.conversationResRef; m_hostTalkSinceMs = m_stateMs; }   // v0.21.289
            if (m_state.conversationResRef != m_trailResRef) { m_trailResRef = m_state.conversationResRef; m_hostTrail.clear(); }
            const int32_t e = m_state.currentEntry;
            if (e >= 0 && (m_hostTrail.empty() || m_hostTrail.back() != e)) {
                m_seqAtHostEntry = m_seqSeen;   // v0.21.300
                m_hostTrail.push_back(e);
                if (m_hostTrail.size() > 128) {
                    m_hostTrail.erase(m_hostTrail.begin());
                    ++m_trailBase;
                }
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
        if (p.kind != 1) m_seqSeen = p.seq;   // v0.21.300: picks and states come in order on one channel
        m_pending.push_back({ p, EngineBridge::NowMs(), false });
        while (m_pending.size() > 16) m_pending.pop_front();
        // v0.21.287 (people session 19 Dec, #8): every host pick of the host's current talk is kept, so a copy of ours that waits at a
        // wheel whose pick went by (dropped, or come before our wheel) can still be answered and catch up
        if (p.kind != 1) {
            if (m_historyResRef != p.conversationResRef) { m_history.clear(); m_historyResRef = p.conversationResRef; }
            m_history.push_back(p);
            if (m_history.size() > 96) m_history.erase(m_history.begin());
        }
        const std::string what = p.kind == 1 ? "took the interrupt (type " + std::to_string(p.reply) + ")"
                               : p.kind == 2 ? "picked reply " + std::to_string(p.reply >> 16) + " (node " + std::to_string(p.reply & 0xFFFF) + ")"
                                             : "picked reply " + std::to_string(p.reply);
        Log(std::string("PortTalk: the host ") + what + " at entry " + std::to_string(p.entry) + " of conversation " +
            std::to_string(p.conversationResRef) + " (#" + std::to_string(p.seq) + ")");
    });
}

// v0.21.414 (ME2 v0.21.316): our copy goes the host's way line by line, so each new line of ours is looked for after the last place it had. A line the host hasn't played
// (yet) leaves the place open, and nothing waits for a copy whose place isn't known
bool PortTalk::TalkCopyRuns() {
    PortGame::ConvState c;
    if (!NetManager::Get().IsClient() || !PortGame::ReadConversation(c) || !c.active || c.ended || c.ambient || c.entry < 0 || !HostTalkIs(c.resRef)) {
        m_copyConv = nullptr;
        return false;
    }
    if (c.conv != m_copyConv || m_copyAt < m_trailBase - 1) { m_copyConv = c.conv; m_copyAt = m_trailBase - 1; m_copyEntry = -1; }
    if (c.entry != m_copyEntry) { m_copyEntry = c.entry; m_copyFound = false; }
    if (!m_copyFound)
        for (size_t i = static_cast<size_t>(m_copyAt + 1 - m_trailBase); i < m_hostTrail.size(); ++i)
            if (m_hostTrail[i] == c.entry) { m_copyAt = m_trailBase + static_cast<int64_t>(i); m_copyFound = true; break; }
    return true;
}

bool PortTalk::CopyShortOf(int64_t place) { return TalkCopyRuns() && m_copyFound && m_copyAt < place; }

void PortTalk::OnSessionEnded() {
    PortHooks::g_blockWheel.store(false);
    m_pending.clear();
    m_history.clear(); m_historyResRef = 0; m_wheelWaitResRef = 0; m_wheelWaitEntry = -1; m_wheelWaitMs = 0;   // v0.21.287
    m_seqSeen = m_seqAtHostEntry = -1;   // v0.21.300
#if ME_GAME == 1
    PrimeRestore("the session ended");   // v0.21.301
#endif
    m_hostPicks.clear(); m_hostPicksResRef = 0; m_lateConv = m_lateSeenConv = nullptr; m_lateSeenRes = 0; m_hostTalkSinceRes = 0; m_hostTalkSinceMs = 0;   // v0.21.289
    m_notHereResRef = 0;
    m_wheelDecidedOn = nullptr;
    m_wheelHiddenOn = nullptr;   // v0.21.287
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
#if ME_GAME == 1
        // v0.21.287 (people session 19 Dec, #8: Alex's talk 303 became ours at 21:41:06 with the wheel we had hidden at 21:39:10
        // still filled, so the game never drew it again: STUCK for 94 s): the handler redraws a wheel only when
        // m_bDisplayingWheel is down (BioSFHandler_Conversation.Update, SFXGame.txt #20475), so the one we hid is lowered here
        // and the game's next Update fills and shows it
        if (!block && m_wheelHiddenOn) {
            UObject* h = m_wheelHiddenOn;
            m_wheelHiddenOn = nullptr;
            EngineBridge& eb = EngineBridge::Get();
            if (eb.IsLiveObject(h) && eb.IsA(h, "BioSFHandler_Conversation") &&
                (Field<uint32_t>(h, Sdk::ConvHandler_Flags) & Sdk::ConvHandler_bDisplayingWheel)) {
                Field<uint32_t>(h, Sdk::ConvHandler_Flags) &= ~Sdk::ConvHandler_bDisplayingWheel;
                if (m_wheelDecidedOn == h) m_wheelDecidedOn = nullptr;
                Log("PortTalk: the wheel we hid is ours now: the game draws it again");
            }
        }
#endif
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
    if (ok) m_wheelHiddenOn = handler;   // v0.21.287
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
    // v0.21.287 (people session 19 Dec, #8: 303's lend flipped mid-talk and the host's pick at entry 0 was dropped, leaving our
    // copy at entry 0 while the host went on to 37): while the host's state still names the conversation that runs here, its
    // picks are for that talk, not late ones (v0.20.51's crash came from picks after the host's talk had ended)
    PortGame::ConvState c;
    if (m_state.active && PortGame::ReadConversation(c) && c.active && !c.ended && c.resRef == m_state.conversationResRef) {
        Log(std::string("PortTalk: our squadmate is ours again (") + why + "), but the host's conversation " + std::to_string(c.resRef) +
            " still runs here too: its picks still answer our wheel");
        return;
    }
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
    if (m_hostPicksResRef != c.resRef) { m_hostPicks.clear(); m_hostPicksResRef = c.resRef; }   // v0.21.289
    m_hostPicks.push_back(p);
    if (m_hostPicks.size() > 96) m_hostPicks.erase(m_hostPicks.begin());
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

bool PortTalk::ReopenVoteFor(uint8_t slot, int32_t resRef, double now) {
    if (!NetManager::Get().IsHost() || !VotingOn() || resRef == 0 || m_voteResRef != resRef || m_voteEntry < 0) return false;
#if ME_GAME == 1
    // v0.21.300 (me1-qa 003610: a player that came into our hub talk at a wheel got no vote there): nobody watched when the wheel came up
    if (m_voteUnwatched && !m_voteDeciding && !m_voteDone && m_voteMask) {
        PortGame::ConvState w;
        if (!PortGame::ReadConversation(w) || !w.active || w.ended || w.resRef != resRef || w.entry != m_voteEntry || w.selected >= 0) return false;
        m_voteUnwatched = false;
        m_voteStartMs = now + 2000.0;   // 2 s more for its copy to reach the wheel
        Log("PortTalk: vote open on conversation " + std::to_string(resRef) + " entry " + std::to_string(m_voteEntry) + " (" +
            PortSquad::Get().PlayerName(slot) + " came into our talk at this wheel): " + m_voteLines);
        return true;
    }
#endif
    if (!m_voteDone || !m_voteNoResult || m_voteUnwatched || !m_voteMask) return false;
    if (m_voteReopenRes == resRef && m_voteReopenEntry == m_voteEntry) return false;   // once per wheel
    PortGame::ConvState c;
    if (!PortGame::ReadConversation(c) || !c.active || c.ended || c.resRef != resRef || c.entry != m_voteEntry || c.selected >= 0) return false;
    m_voteReopenRes = resRef; m_voteReopenEntry = m_voteEntry;
    m_voteDone = false; m_voteNoResult = false;
    m_voteStartMs = now + 2000.0;   // 2 s more for its copy to reach the wheel
    Log("PortTalk: vote open again on conversation " + std::to_string(resRef) + " entry " + std::to_string(m_voteEntry) + " (" +
        PortSquad::Get().PlayerName(slot) + " came back into our talk; the vote had closed with no result while it was away): " + m_voteLines);
    return true;
}

int PortTalk::ResendTalkTo(uint8_t slot, int32_t resRef) {
    if (!NetManager::Get().IsHost() || resRef == 0 || m_hostPicksResRef != resRef) return 0;
    for (const DialogueChoicePacket& p : m_hostPicks) NetManager::Get().SendToSlot(slot, CH_WORLD, p, true);
    return static_cast<int>(m_hostPicks.size());
}

#if ME_GAME == 1
// v0.21.295 (me1-qa 003588 and 003571: a client's late copy of 891 ended 0.1 s after it started at its wheel, no pick of ours, no
// end of ours): what ME1's conversation says about itself and its actors, read at its start and again if it ends within 3 s.
static std::string QuickConvState(UObject* conv) {
    EngineBridge& eb = EngineBridge::Get();
    if (!conv || !eb.IsLiveObject(conv)) return "(the conversation object is gone)";
    const uint32_t f = Field<uint32_t>(conv, Sdk::Conversation_Flags2C0);
    char head[160];
    snprintf(head, sizeof(head), "flags 0x%X (ended %d, over %d, failed %d, interrupted %d, skip %d, kismet %d), entry %d, pick %d",
             f, (f & Sdk::Conversation_bConversationEnded) ? 1 : 0, (f & Sdk::Conversation_bConversationOver) ? 1 : 0,
             (f & Sdk::Conversation_bFailed) ? 1 : 0, (f & Sdk::Conversation_bInterrupted) ? 1 : 0, (f & Sdk::Conversation_bSkipRequested) ? 1 : 0,
             (f & Sdk::Conversation_bKismetInitiated) ? 1 : 0, Field<int32_t>(conv, Sdk::Conversation_CurrentEntry),
             Field<int32_t>(conv, Sdk::Conversation_SelectedReply));
    std::string out = head;
    APawn* me = eb.PlayerPawn();
    const struct { const char* n; size_t off; } who[] = { { "owner", Sdk::Conversation_Owner }, { "player", Sdk::Conversation_Player },
                                                         { "speaker", Sdk::Conversation_Speaker }, { "listener", Sdk::Conversation_Listener } };
    for (const auto& w : who) {
        UObject* a = Field<UObject*>(conv, w.off);
        out += std::string("; ") + w.n + " ";
        if (!a) { out += "none"; continue; }
        if (!eb.IsLiveObject(a) || !eb.IsA(a, "Actor")) { out += "(not a live actor)"; continue; }
        AActor* act = static_cast<AActor*>(a);
        char t[120];
        const float d = me ? (eb.Location(act) - eb.Location(me)).Size() : -1.0f;
        snprintf(t, sizeof(t), " (hidden %d, %.0f units from our player pawn)", (Field<uint32_t>(act, Sdk::Actor_HiddenFlags) & Sdk::Actor_bHidden) ? 1 : 0, d);
        out += eb.FullPath(a, 4) + (a == me ? " = our player pawn" : "") + t;
    }
    // v0.21.296: the room of the talk's op (its Kismet start), as our streaming has it
    if (UObject* op = Field<UObject*>(conv, Sdk::Conversation_KismetStart); op && eb.IsLiveObject(op)) {
        const std::string path = eb.FullPath(op, 12);
        const std::string pkg = path.substr(0, path.find('.'));
        const int st = eb.StreamingLevelState(pkg);
        out += "; its op's room " + pkg + " " + (st == 2 ? "shown" : st == 1 ? "loaded, not shown" : st == 0 ? "not loaded" : "(not a streaming level)");
    }
    return out;
}

// v0.21.299 (me1-qa 003605: our late copy of Chakwas's 891 answered each wheel the host's picks didn't cover with reply 0, which loops
// 11 -> 12 -> 14 -> 11, and stayed 3 minutes short of the host's entry 17): the conversation's own node graph (entry -> its replies ->
// each reply's next entries), read with strides checked against the whole graph (SdkLayout LE1; a stride that reads any count or index
// out of range is refused), searched breadth-first from our wheel for the host's entry. Returns the wheel position to take, or -1.
namespace {
struct ConvGraph { std::vector<std::vector<int32_t>> entryReplies; std::vector<std::vector<int32_t>> replyEntries; std::string how; size_t entryStride = 0; };
bool ReadConvGraph(UObject* conv, ConvGraph& g) {
    auto& entries = Field<TArray<uint8_t>>(conv, Sdk::Conversation_EntryList);
    auto& replies = Field<TArray<uint8_t>>(conv, Sdk::Conversation_ReplyList);
    if (!entries.Data || !replies.Data || entries.Count <= 0 || replies.Count <= 0 || entries.Count > 4000 || replies.Count > 4000) {
        g.how = "node lists unreadable";
        return false;
    }
    auto readInts = [](const TArray<int32_t>& a, int maxCount, int32_t limit, std::vector<int32_t>* out) {
        if (a.Count < 0 || a.Count > maxCount || (a.Count > 0 && (!a.Data || IsBadReadPtr(a.Data, static_cast<size_t>(a.Count) * 4)))) return false;
        for (int i = 0; i < a.Count; ++i) {
            if (a.Data[i] < -1 || a.Data[i] >= limit) return false;
            if (out) out->push_back(a.Data[i]);
        }
        return true;
    };
    for (size_t rs : { Sdk::ReplyNode_Stride, size_t(0x59), size_t(0x60) }) {
        if (IsBadReadPtr(replies.Data, static_cast<size_t>(replies.Count) * rs)) continue;
        bool ok = true;
        for (int r = 0; r < replies.Count && ok; ++r)
            ok = readInts(Field<TArray<int32_t>>(replies.Data + static_cast<size_t>(r) * rs, Sdk::ReplyNode_EntryList), 64, entries.Count, nullptr);
        if (!ok) continue;
        for (size_t es : { Sdk::EntryNode_Stride, size_t(0x70) })
            for (size_t ds : { Sdk::ReplyDetails_Stride, size_t(0x19), size_t(0x20) }) {
                if (IsBadReadPtr(entries.Data, static_cast<size_t>(entries.Count) * es)) continue;
                bool good = true;
                std::vector<std::vector<int32_t>> er(static_cast<size_t>(entries.Count));
                for (int e = 0; e < entries.Count && good; ++e) {
                    auto& det = Field<TArray<uint8_t>>(entries.Data + static_cast<size_t>(e) * es, Sdk::EntryNode_ReplyListNew);
                    if (det.Count < 0 || det.Count > 32 || (det.Count > 0 && (!det.Data || IsBadReadPtr(det.Data, static_cast<size_t>(det.Count) * ds)))) { good = false; break; }
                    for (int k = 0; k < det.Count; ++k) {
                        const int32_t ri = Field<int32_t>(det.Data + static_cast<size_t>(k) * ds, Sdk::ReplyDetails_nIndex);
                        if (ri < -1 || ri >= replies.Count) { good = false; break; }
                        er[static_cast<size_t>(e)].push_back(ri);
                    }
                }
                if (!good) continue;
                g.entryReplies.swap(er);
                g.entryStride = es;
                g.replyEntries.assign(static_cast<size_t>(replies.Count), {});
                for (int r = 0; r < replies.Count; ++r)
                    readInts(Field<TArray<int32_t>>(replies.Data + static_cast<size_t>(r) * rs, Sdk::ReplyNode_EntryList), 64, entries.Count, &g.replyEntries[static_cast<size_t>(r)]);
                char b[96];
                snprintf(b, sizeof b, "%d entries, %d replies; strides 0x%zX/0x%zX/0x%zX", entries.Count, replies.Count, es, ds, rs);
                g.how = b;
                return true;
            }
    }
    g.how = "no stride reads the whole graph";
    return false;
}
}   // namespace

static int PathReplyToward(UObject* conv, int32_t from, const std::vector<int32_t>& wheel, const std::vector<int32_t>& targets, std::string& why) {
    ConvGraph g;
    if (!ReadConvGraph(conv, g)) { why = g.how; return -1; }
    if (from < 0 || static_cast<size_t>(from) >= g.entryReplies.size()) { why = "our entry isn't in the graph (" + g.how + ")"; return -1; }
    const std::vector<int32_t>& ours = g.entryReplies[static_cast<size_t>(from)];
    // breadth-first over entries; firstPos = the wheel position each entry was first reached through
    std::vector<int> firstPos(g.entryReplies.size(), -1), steps(g.entryReplies.size(), -1);
    std::vector<int32_t> queue;
    for (size_t i = 0; i < wheel.size(); ++i) {
        const int32_t v = wheel[i];
        if (v < 0 || static_cast<size_t>(v) >= ours.size()) continue;   // a wheel value is a position in the entry's ReplyListNew
        const int32_t r = ours[static_cast<size_t>(v)];
        if (r < 0) continue;
        for (int32_t e : g.replyEntries[static_cast<size_t>(r)])
            if (e >= 0 && e != from && steps[static_cast<size_t>(e)] < 0) { steps[static_cast<size_t>(e)] = 1; firstPos[static_cast<size_t>(e)] = static_cast<int>(i); queue.push_back(e); }
    }
    for (size_t q = 0; q < queue.size(); ++q) {
        const int32_t e = queue[q];
        if (std::find(targets.begin(), targets.end(), e) != targets.end()) {
            why = "the host's entry " + std::to_string(e) + " is " + std::to_string(steps[static_cast<size_t>(e)]) + " entr" + (steps[static_cast<size_t>(e)] == 1 ? "y" : "ies") +
                  " on (" + g.how + ")";
            return firstPos[static_cast<size_t>(e)];
        }
        for (int32_t r : g.entryReplies[static_cast<size_t>(e)])
            if (r >= 0)
                for (int32_t n : g.replyEntries[static_cast<size_t>(r)])
                    if (n >= 0 && n != from && steps[static_cast<size_t>(n)] < 0) {
                        steps[static_cast<size_t>(n)] = steps[static_cast<size_t>(e)] + 1;
                        firstPos[static_cast<size_t>(n)] = firstPos[static_cast<size_t>(e)];
                        queue.push_back(n);
                    }
    }
    why = "no path from entry " + std::to_string(from) + " to the host's entries (" + g.how + ")";
    return -1;
}

// ME1 v0.21.301 (me1-qa 003611, the Normandy intro's 916: its entry 0 plays only while plot bool 5123 is off and sets it as it plays;
// the bool reached us before the talk did, so our copy began at the next start, entry 9, a dead end: it ended 1.2 s later and our own
// drop to Eden Prime ran 25 s before the host's). A talk's starts are tried in order, each with its condition (m_StartingList), and the
// host's talk has changed what they read. Our copy starts at the host's line instead: the first start is that entry, with no condition,
// until our copy runs (then the lists are put back). Late (4 s or more after the host's) = the host's entry now, else its first.
std::string PortTalk::PrimeStart(UObject* op, double now) {
    EngineBridge& eb = EngineBridge::Get();
    if (!NetManager::Get().IsClient() || !op) return "";
    PrimeRestore("another talk starts");
    UObject* conv = Field<UObject*>(op, Sdk::StartConversation_Conv);
    if (!conv || !eb.IsLiveObject(conv) || !eb.IsA(conv, "BioConversation")) return "";
    const int32_t res = Field<int32_t>(conv, Sdk::Conversation_ResRefID);
    if (!HostTalkIs(res) || m_trailResRef != res || m_hostTrail.empty()) return "";
    const bool late = m_hostTalkSinceRes == res && m_hostTalkSinceMs > 0 && now - m_hostTalkSinceMs >= 4000.0;
    int32_t want = late ? m_state.currentEntry : m_hostTrail.front();
    auto& starts = Field<TArray<int32_t>>(conv, Sdk::Conversation_StartingList);
    auto& entries = Field<TArray<uint8_t>>(conv, Sdk::Conversation_EntryList);
    ConvGraph g;
    if (want < 0 || !starts.Data || starts.Count < 1 || starts.Count > 256 || IsBadReadPtr(starts.Data, static_cast<size_t>(starts.Count) * 4) ||
        !ReadConvGraph(conv, g) || g.entryStride != Sdk::EntryNode_Stride || want >= entries.Count)
        return "; it can't be made to start at the host's entry " + std::to_string(want) + " (" + g.how + ")";
    // v0.21.303 (me1-qa 003617: Kirrahe's talk begun at the host's entry 11 left him out of the shot: its start 9 and line 10 come
    // before it, skipped): one of the conversation's own starts that leads to the host's entry within 4 lines is taken instead;
    // LateCopyTick skips from there to the host's line, so those lines still start (the shortest way wins, else the host's entry itself)
    std::string via;
    if (late) {
        constexpr int kMaxLead = 4;
        std::vector<int> dist(static_cast<size_t>(entries.Count), -1);
        int best = kMaxLead + 1;
        int32_t from = want;
        for (int s = 0; s < starts.Count; ++s) {
            const int32_t st = starts.Data[s];
            if (st < 0 || st >= entries.Count) continue;
            std::fill(dist.begin(), dist.end(), -1);
            std::vector<int32_t> frontier{ st };
            dist[static_cast<size_t>(st)] = 0;
            for (int step = 1; step <= kMaxLead && dist[static_cast<size_t>(want)] < 0 && !frontier.empty(); ++step) {
                std::vector<int32_t> next;
                for (int32_t e : frontier)
                    for (int32_t rp : g.entryReplies[static_cast<size_t>(e)]) {
                        if (rp < 0) continue;
                        for (int32_t to : g.replyEntries[static_cast<size_t>(rp)])
                            if (to >= 0 && dist[static_cast<size_t>(to)] < 0) { dist[static_cast<size_t>(to)] = step; next.push_back(to); }
                    }
                frontier.swap(next);
            }
            const int len = dist[static_cast<size_t>(want)];
            if (len >= 0 && len < best) { best = len; from = st; }
        }
        if (from != want) {
            via = "; begun at " + std::to_string(from) + ", the conversation's own start " + std::to_string(best) + " line(s) before it";
            want = from;
        }
    }
    uint8_t* node = entries.Data + static_cast<size_t>(want) * g.entryStride;
    m_prime = StartPrime{};
    m_prime.conv = conv; m_prime.resRef = res; m_prime.entry = want; m_prime.atMs = now;
    m_prime.startData = starts.Data; m_prime.entryData = entries.Data;
    m_prime.oldStart = starts.Data[0];
    m_prime.oldFunc = Field<int32_t>(node, Sdk::DialogNode_ConditionalFunc);
    m_prime.oldParam = Field<int32_t>(node, Sdk::DialogNode_ConditionalParam);
    m_prime.oldFire = Field<uint32_t>(node, Sdk::DialogNode_Flags) & Sdk::DialogNode_bFireConditional;
    starts.Data[0] = want;
    Field<int32_t>(node, Sdk::DialogNode_ConditionalFunc) = -1;
    Field<int32_t>(node, Sdk::DialogNode_ConditionalParam) = -1;
    Field<uint32_t>(node, Sdk::DialogNode_Flags) |= Sdk::DialogNode_bFireConditional;
    return "; it starts at the host's " + std::string(late ? "entry now, " : "first entry, ") + std::to_string(late ? m_state.currentEntry : want) + via + " (its own first start: " +
           std::to_string(m_prime.oldStart) + "; the entry's condition was " + std::to_string(m_prime.oldFunc) + ")";
}

void PortTalk::PrimeRestore(const char* why) {
    if (!m_prime.conv) return;
    const StartPrime s = m_prime;
    m_prime = StartPrime{};
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsLiveObject(s.conv) || !eb.IsA(s.conv, "BioConversation") || Field<int32_t>(s.conv, Sdk::Conversation_ResRefID) != s.resRef) return;   // unloaded
    auto& starts = Field<TArray<int32_t>>(s.conv, Sdk::Conversation_StartingList);
    auto& entries = Field<TArray<uint8_t>>(s.conv, Sdk::Conversation_EntryList);
    if (starts.Data != s.startData || entries.Data != s.entryData || starts.Count < 1 || s.entry >= entries.Count) return;
    starts.Data[0] = s.oldStart;
    uint8_t* node = entries.Data + static_cast<size_t>(s.entry) * Sdk::EntryNode_Stride;
    Field<int32_t>(node, Sdk::DialogNode_ConditionalFunc) = s.oldFunc;
    Field<int32_t>(node, Sdk::DialogNode_ConditionalParam) = s.oldParam;
    uint32_t& fl = Field<uint32_t>(node, Sdk::DialogNode_Flags);
    fl = (fl & ~Sdk::DialogNode_bFireConditional) | s.oldFire;
    Log("PortTalk: conversation " + std::to_string(s.resRef) + "'s own starts are back (" + why + ")");
}

void PortTalk::PrimeTick(double now) {
    if (!m_prime.conv) return;
    PortGame::ConvState c;
    if (PortGame::ReadConversation(c) && c.active && c.conv == m_prime.conv && c.entry >= 0) {
        const std::string why = "our copy began at entry " + std::to_string(c.entry) + ", asked for " + std::to_string(m_prime.entry);
        PrimeRestore(why.c_str());
    } else if (now - m_prime.atMs > 10000.0) {
        PrimeRestore("our copy didn't begin within 10 s");
    }
}

// v0.21.289 (ME1, DECISIONS bc8cb9c4, the user: "for these long scenes it can leave them unable to participate for a long time"): our
// copy of the host's talk that starts here 4 s or more after the host's did, at another entry than the host's (we joined or reloaded
// mid-talk, or its level had to load first), is run forward to the host's line: each line is skipped (BioConversation.SkipNode every
// 0.3 s, a one-reply line answered with it), each wheel answered with the host's pick at that entry (resent to us by the host), or
// reply 0 after 2.5 s for a wheel the host answered before its picks were kept. It ends at the host's entry or one of its last two.
void PortTalk::LateCopyTick(double now) {
    if (!NetManager::Get().IsClient()) return;
    PortGame::ConvState c;
    if (!PortGame::ReadConversation(c) || !c.active || c.ended || c.ambient || !HostTalkIs(c.resRef)) {
        if (m_lateConv) Log("PortTalk: our late copy of the host's conversation is gone (" + std::to_string(m_lateSkips) + " lines skipped, " +
                            std::to_string(m_lateWheels) + " wheels answered)");
        if (m_quickConv) {   // v0.21.295
            if (now - m_quickSinceMs < 3000.0)
                Log("PortTalk: our copy of the host's conversation ended " + std::to_string(static_cast<int>(now - m_quickSinceMs)) +
                    " ms after it started here. At its start: " + m_quickStart + ". Now: " + QuickConvState(m_quickConv) + "; game mode " +
                    PortGame::ModeName(EngineBridge::Get().CurrentGameMode()));
            m_quickConv = nullptr;
        }
        m_lateConv = nullptr;
        if (!PortGame::ReadConversation(c) || !c.active) { m_lateSeenConv = nullptr; m_lateSeenRes = 0; }
        return;
    }
    if (c.conv != m_lateSeenConv || c.resRef != m_lateSeenRes) {   // a copy of the host's talk just started here
        m_lateSeenConv = c.conv; m_lateSeenRes = c.resRef;
        m_quickConv = c.conv; m_quickSinceMs = now; m_quickStart = QuickConvState(c.conv);   // v0.21.295
        const double hostFor = m_hostTalkSinceRes == c.resRef && m_hostTalkSinceMs > 0 ? now - m_hostTalkSinceMs : 0.0;
        if (hostFor >= 4000.0 && m_state.currentEntry >= 0 && c.entry != m_state.currentEntry) {
            m_lateConv = c.conv; m_lateSkips = 0; m_lateWheels = 0; m_lateNextMs = now + 500.0; m_lateWheelEntry = -1; m_lateSinceMs = now; m_lateLoggedEntry = -1;
            Log("PortTalk: joining the host's conversation " + std::to_string(c.resRef) + " late: ours started " +
                std::to_string(static_cast<int>(hostFor / 1000.0)) + " s after the host's, at entry " + std::to_string(c.entry) +
                "; the host is at entry " + std::to_string(m_state.currentEntry) + " (" + std::to_string(m_history.size()) + " host picks known)");
        }
        return;
    }
    if (c.conv != m_lateConv) return;
    const size_t n = m_hostTrail.size();
    const bool there = c.entry == m_state.currentEntry || (n >= 1 && c.entry == m_hostTrail[n - 1]) || (n >= 2 && c.entry == m_hostTrail[n - 2]);
    if (there) {
        Log("PortTalk: joined the host's conversation " + std::to_string(c.resRef) + " partway: at entry " + std::to_string(c.entry) + " with the host after " +
            std::to_string(static_cast<int>((now - m_lateSinceMs) / 1000.0)) + " s (" + std::to_string(m_lateSkips) + " lines skipped, " +
            std::to_string(m_lateWheels) + " wheels answered)");
        m_lateConv = nullptr;
        m_cmpEntry = -1;   // v0.21.300 (003610: N3169.talkline failed once per join, on the last line of the way here): judged from here on
        return;
    }
    if (now < m_lateNextMs) return;
    m_lateNextMs = now + 300.0;
    if (m_lateSkips >= 400 || now - m_lateSinceMs > 180000.0) {
        Log("PortTalk: late start of conversation " + std::to_string(c.resRef) + " refused: still at entry " + std::to_string(c.entry) + " after " +
            std::to_string(m_lateSkips) + " skips; it plays on from here");
        m_lateConv = nullptr;
        return;
    }
    EngineBridge& eb = EngineBridge::Get();
    if (c.replies.size() >= 2) {   // a wheel
        if (c.selected >= 0) return;   // answered; the line after it comes
        if (m_lateWheelEntry != c.entry) { m_lateWheelEntry = c.entry; m_lateWheelMs = now; }
        if (now - m_lateWheelMs < 800.0) return;   // v0.21.293 (003571): a wheel answered at once ended the conversation
        if (m_historyResRef == c.resRef)
            for (auto h = m_history.rbegin(); h != m_history.rend(); ++h) {
                if (h->entry != c.entry || h->kind == 1) continue;
                int32_t pos = h->reply;
                if (h->kind == 2) {
                    const int32_t want = h->reply & 0xFFFF;
                    pos = h->reply >> 16;
                    const auto f = std::find(c.replies.begin(), c.replies.end(), want);
                    if (f != c.replies.end()) pos = static_cast<int32_t>(f - c.replies.begin());
                }
                const bool ok = PortGame::ChooseReply(c.conv, pos);
                ++m_lateWheels;
                Log("PortTalk: late copy of conversation " + std::to_string(c.resRef) + ": our wheel at entry " + std::to_string(c.entry) +
                    " answered with the host's pick #" + std::to_string(h->seq) + " (reply " + std::to_string(pos) + "): " + (ok ? "QueueReply OK" : "QueueReply REFUSED"));
                m_lateNextMs = now + 600.0;
                return;
            }
        // v0.21.299 (003605): no host pick for this wheel: the reply toward the host's entry by the conversation's own graph, the line
        // before the wheel skipped once it is queued; reply 0 only when the graph has no path (each logged once per entry)
        std::vector<int32_t> targets{ m_state.currentEntry };
        if (n >= 1) targets.push_back(m_hostTrail[n - 1]);
        if (n >= 2) targets.push_back(m_hostTrail[n - 2]);
        std::string why;
        const int pos = PathReplyToward(c.conv, c.entry, c.replies, targets, why);
        if (pos < 0 && now - m_lateWheelMs < 2500.0) return;
        const int take = pos >= 0 ? pos : 0;
        const bool ok = PortGame::ChooseReply(c.conv, take);
        Sdk::Parms::BoolReturn skw{ 0 };
        if (ok) eb.Call(c.conv, "SkipNode", "BioConversation", &skw);
        if (m_lateLoggedEntry != c.entry) {
            m_lateLoggedEntry = c.entry;
            ++m_lateWheels;
            Log("PortTalk: late copy of conversation " + std::to_string(c.resRef) + ": no host pick known for our wheel at entry " + std::to_string(c.entry) +
                (pos >= 0 ? "; reply " + std::to_string(take) + " (node " + std::to_string(c.replies[static_cast<size_t>(take)]) + ") leads toward it: " + why
                          : "; reply 0 taken (" + why + ")") +
                ": " + (ok ? "QueueReply OK" : "QueueReply REFUSED") + (ok ? (skw.ReturnValue ? ", its line skipped" : ", its line plays") : ""));
        }
        m_lateNextMs = now + 600.0;
        return;
    }
    Sdk::Parms::BoolReturn sk{ 0 };
    eb.Call(c.conv, "SkipNode", "BioConversation", &sk);
    std::string how = sk.ReturnValue ? "SkipNode ok" : "SkipNode refused";
    if (!sk.ReturnValue && c.replies.size() == 1 && c.replies[0] >= 0 && c.selected < 0) {
        const bool q = PortGame::ChooseReply(c.conv, 0);
        Sdk::Parms::BoolReturn sk2{ 0 };
        if (q) eb.Call(c.conv, "SkipNode", "BioConversation", &sk2);
        how = !q ? "SkipNode refused, QueueReply(0) refused" : sk2.ReturnValue ? "QueueReply(0) + SkipNode ok" : "QueueReply(0) ok, SkipNode refused";
    }
    if (m_lateSkips++ % 20 == 0)
        Log("PortTalk: late copy of conversation " + std::to_string(c.resRef) + ": at entry " + std::to_string(c.entry) + ", the host at " +
            std::to_string(m_state.currentEntry) + "; " + how + " (skip " + std::to_string(m_lateSkips) + ")");
}
#endif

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
    if (m_lateConv && c.conv == m_lateConv) return;   // v0.21.289: LateCopyTick drives it
    if (c.conv != m_catchConv) { m_catchConv = c.conv; m_catchSkips = 0; m_catchNextMs = 0; m_catchLongLogged = false; m_catchLastHow.clear(); }
#if ME_GAME == 1
    // v0.21.397: the 60 tries count per line: on an entry with bSkippable off SkipNode answers TRUE and does nothing, and 18 s of those ended the catch-up
    if (c.entry != m_catchEntry) { m_catchEntry = c.entry; if (m_catchSkips > 1) m_catchSkips = 1; }   // 1: not logged as a new catch-up
#endif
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

// ME2 v0.21.133 (me2-qa 003169, Jack's loyalty juncvl_jungle_h_dlg: reply 2 leads to one variant of a line per squadmate, each gated by
// BioAutoConditionals.F60 (the speaker's InPlayerParty), the first that passes plays; the host showed 'Jacob: It was a mistake coming
// back here', the client 'Miranda: ...'; InPlayerParty matched on both screens in 003179). Each game picks its conversation's lines
// itself, so a conditional that reads differently on a client gives it another line. Client: a line of ours is checked against the
// host's path (m_hostTrail, the host's entries in its state packets) 4 s after it starts, or when it ends sooner; one the host never
// played is logged with its speaker and the host's last entries. Ambient talks and our own conversations (another resref) are skipped.
void PortTalk::EntryCompareTick(double now) {
    if ((GameInfo::kGameId != 2 && GameInfo::kGameId != 1) || !NetManager::Get().IsClient()) return;
    PortGame::ConvState c;
    const bool have = PortGame::ReadConversation(c) && c.active && !c.ended && !c.ambient && c.entry >= 0 && m_trailResRef != 0 && c.resRef == m_trailResRef;
    auto inTrail = [&](int32_t e) { return std::find(m_hostTrail.begin(), m_hostTrail.end(), e) != m_hostTrail.end(); };
    auto check = [&]() {
        m_cmpChecked = true;
        if (m_cmpEntry < 0 || inTrail(m_cmpEntry) || m_cmpLogs >= 5) return;
#if ME_GAME == 1
        if (m_lateConv && m_cmpConv == m_lateConv) return;   // v0.21.299: a late copy runs lines the host passed on its way to the host
#endif
        ++m_cmpLogs;
        std::string tail;
        const size_t from = m_hostTrail.size() > 6 ? m_hostTrail.size() - 6 : 0;
        for (size_t i = from; i < m_hostTrail.size(); ++i) tail += (tail.empty() ? "" : ", ") + std::to_string(m_hostTrail[i]);
        char d[300];
        snprintf(d, sizeof(d), "our copy of the host's conversation %d played entry %d (speaker %s), which the host's game didn't play (its last entries: %s)",
                 static_cast<int>(m_trailResRef), static_cast<int>(m_cmpEntry), m_cmpSpeaker.c_str(), tail.empty() ? "none" : tail.c_str());
        Log(std::string("PortTalk: ") + d);
        COOP_EXPECT_MSG(false, "N3169.talkline", d);
    };
#if ME_GAME == 1
    // v0.21.406 (E4575-1, RUNT 004575/004577: talk 1876 in the opening's film, where we were 1.4 s ahead)
    auto early = [&]() {
        if (inTrail(m_cmpEntry) || now - m_cmpSinceMs > 4000.0 || m_cmpEarly.size() >= 16) return false;
        m_cmpEarly.push_back({ m_trailResRef, m_cmpEntry, m_cmpSpeaker, m_cmpSinceMs });
        m_cmpChecked = true;
        return true;
    };
    for (size_t i = 0; i < m_cmpEarly.size();) {
        const EarlyLine l = m_cmpEarly[i];
        const bool same = l.resRef == m_trailResRef;
        if (same && !inTrail(l.entry) && now - l.sinceMs <= 4000.0) { ++i; continue; }
        m_cmpEarly.erase(m_cmpEarly.begin() + static_cast<std::ptrdiff_t>(i));
        if (!same || inTrail(l.entry)) continue;   // the host's talk is over, or it came to the line
        const int32_t e = m_cmpEntry; const std::string sp = m_cmpSpeaker; const bool ch = m_cmpChecked;
        m_cmpEntry = l.entry; m_cmpSpeaker = l.speaker;
        check();
        m_cmpEntry = e; m_cmpSpeaker = sp; m_cmpChecked = ch;
    }
#else
    auto early = []() { return false; };
#endif
    if (!have) {
        if (m_cmpEntry >= 0 && !m_cmpChecked && m_trailResRef != 0 && !early()) check();   // our talk ended or moved off the host's: judge the last line
        if (!m_trailResRef) { m_cmpConv = nullptr; m_cmpLogs = 0; }
        m_cmpEntry = -1;
        return;
    }
    if (c.conv != m_cmpConv) { m_cmpConv = c.conv; m_cmpLogs = 0; m_cmpEntry = -1; }
    if (c.entry != m_cmpEntry) {
        if (m_cmpEntry >= 0 && !m_cmpChecked && !early()) check();
        EngineBridge& eb = EngineBridge::Get();
        m_cmpEntry = c.entry;
        m_cmpSinceMs = now;
        m_cmpChecked = false;
        m_cmpSpeaker = c.speaker && eb.IsLiveObject(c.speaker) ? eb.NameWithNumber(c.speaker) + " '" + eb.FNameToString(eb.TagOf(c.speaker)) + "'" : std::string("none");
        return;
    }
    if (!m_cmpChecked && (inTrail(m_cmpEntry) || now - m_cmpSinceMs > 4000.0)) check();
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
    if (!m_hostCopyLeftMs) { m_hostCopyLeftMs = now; m_hostCopyHeldLogged = false; return; }
    // ME2 v0.21.135 (me2-qa 003190, Thane's shuttle talk 731: entry 2 hands over to a Bink movie, and for its 9 s neither game has
    // the talk in the world's current slot (the host's state said ended); 2 s in we ended our paused copy; after the movie the host's
    // talk went on (StartConversation_2) and ours came back onto entry 5's wheel unseen by this module, the host's picks dropped,
    // our wheel left up to the end): while the host is in a cutscene or a scene of ours plays, the 2 s count waits and starts again after
    if (PortSquad::Get().HostInCinematic() || PortScenes::Get().OurCinematicPlaying(nullptr)) {
        if (!m_hostCopyHeldLogged) {
            m_hostCopyHeldLogged = true;
            Log("PortTalk: our copy of the host's conversation " + std::to_string(m_hostCopyResRef) + " is out of the current slot while " +
                (PortSquad::Get().HostInCinematic() ? "the host is in a cutscene" : "a scene of ours plays") + ": left alone until it ends");
        }
        m_hostCopyLeftMs = now;
        return;
    }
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
#if ME_GAME == 2
    // v0.21.180 (me2-qa 003447 and 003455, BioP_EndGm3: our copy of 2267 stood on entry 33, a line with no replies, and the forced
    // EndConversation crashed the game twice at MassEffect2.exe+0xa4293a; ME1 v0.21.52 saw the same on a line still playing): a copy
    // on a line (no replies, no pick) is first moved on by the game's own SkipNode, up to 3 times 4 s apart, so it ends itself
    if (c.conv != m_staleSkipConv) { m_staleSkipConv = c.conv; m_staleSkips = 0; }
    if (c.replies.empty() && c.selected < 0 && m_staleSkips < 3 && c.conv && EngineBridge::Get().IsLiveObject(c.conv)) {
        ++m_staleSkips;
        Sdk::Parms::BoolReturn sk{ 0 };
        const bool called = EngineBridge::Get().Call(c.conv, "SkipNode", "BioConversation", &sk);
        Log("PortTalk: our copy of the host's conversation " + std::to_string(c.resRef) + " stands on entry " + std::to_string(c.entry) +
            " (a line, no replies) after the host's end: SkipNode " + (!called ? "FAILED" : sk.ReturnValue ? "ok" : "refused") +
            " (try " + std::to_string(m_staleSkips) + " of 3; it ends itself, no forced end yet)");
        m_staleMovedMs = now;
        return;
    }
#endif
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

// ME1 v0.21.300 (me1-qa 003610, J-b: the host picked reply 2 at entry 17 of 891, which leads back to 17, and waited there; the client that
// had reloaded meanwhile was sent that pick again, caught up, and answered its wheel at 17 with it, going round again without the
// host): while the host stands at an entry, every pick we had for it before the host came to it belongs to an earlier visit
void PortTalk::DropOldPicks(int32_t resRef, int32_t entry) {
    if (!m_state.active || m_state.conversationResRef != resRef || m_state.currentEntry != entry || m_seqAtHostEntry < 0) return;
    auto old = [&](const DialogueChoicePacket& p) { return p.kind != 1 && p.conversationResRef == resRef && p.entry == entry && p.seq <= m_seqAtHostEntry; };
    int n = 0;
    for (auto it = m_pending.begin(); it != m_pending.end();) { if (old(it->p)) { it = m_pending.erase(it); ++n; } else ++it; }
    for (auto it = m_history.begin(); it != m_history.end();) { if (old(*it)) { it = m_history.erase(it); ++n; } else ++it; }
    if (n) Log("PortTalk: our wheel is at entry " + std::to_string(entry) + " of conversation " + std::to_string(resRef) + ", where the host is again: " +
               std::to_string(n) + " pick(s) of its earlier visit(s) dropped (up to #" + std::to_string(m_seqAtHostEntry) + ")");
}

#if ME_GAME == 2
// v0.21.308 (E220-1, 000220: the host's Joker began at entry 22, our copy 1.4 s later at 44): a talk takes the first of its starts whose condition holds,
// and the host's first line had changed a plot bool by then, which reached us first. As in ME1 (v0.21.301): the first start is the host's first line, with
// no condition, until our copy runs or 10 s have passed. A copy that falls behind is caught up by CatchUpTick
namespace {
struct PrimedLE2 { UObject* conv = nullptr; int32_t index = -1, res = 0, entry = -1, start = 0, func = 0, param = 0; uint32_t fire = 0; double atMs = 0; void* starts = nullptr; uint8_t* entries = nullptr; };
PrimedLE2 s_primed;
void PrimedBack(const char* why) {
    if (!s_primed.conv) return;
    const PrimedLE2 p = s_primed;
    s_primed = PrimedLE2{};
    EngineBridge& eb = EngineBridge::Get();
    if (!eb.IsLiveAt(p.conv, p.index) || !eb.IsLiveObject(p.conv) || !eb.IsA(p.conv, "BioConversation") || Field<int32_t>(p.conv, Sdk::Conversation_ResRefID) != p.res) return;   // unloaded
    auto& starts = Field<TArray<int32_t>>(p.conv, Sdk::Conversation_StartingList);
    auto& entries = Field<TArray<uint8_t>>(p.conv, Sdk::Conversation_EntryList);
    if (starts.Data != p.starts || entries.Data != p.entries || starts.Count < 1 || p.entry >= entries.Count) return;
    starts.Data[0] = p.start;
    uint8_t* node = entries.Data + static_cast<size_t>(p.entry) * Sdk::EntryNode_Stride;
    Field<int32_t>(node, Sdk::DialogNode_ConditionalFunc) = p.func;
    Field<int32_t>(node, Sdk::DialogNode_ConditionalParam) = p.param;
    uint32_t& fl = Field<uint32_t>(node, Sdk::DialogNode_Flags);
    fl = (fl & ~Sdk::DialogNode_bFireConditional) | p.fire;
    Log("PortTalk: conversation " + std::to_string(p.res) + "'s own starts are back (" + why + ")");
}
} // namespace

std::string PortTalk::PrimeStartLE2(void* op, double now) {
    EngineBridge& eb = EngineBridge::Get();
    PrimedBack("another talk starts");
    UObject* conv = op ? Field<UObject*>(op, Sdk::StartConversation_Conv) : nullptr;
    if (!NetManager::Get().IsClient() || !conv || !eb.IsLiveObject(conv) || !eb.IsA(conv, "BioConversation")) return "";
    const int32_t res = Field<int32_t>(conv, Sdk::Conversation_ResRefID);
    if (!HostTalkIs(res) || m_trailResRef != res || m_hostTrail.empty()) return "; the host's first line isn't known here (its talk now: " + std::to_string(m_state.active ? m_state.conversationResRef : 0) + ")";
    const int32_t want = m_hostTrail.front();
    auto& starts = Field<TArray<int32_t>>(conv, Sdk::Conversation_StartingList);
    auto& entries = Field<TArray<uint8_t>>(conv, Sdk::Conversation_EntryList);
    if (!starts.Data || starts.Count < 1 || starts.Count > 256 || !entries.Data || want < 0 || want >= entries.Count || entries.Count > 4096 ||
        IsBadReadPtr(starts.Data, static_cast<size_t>(starts.Count) * 4) || IsBadReadPtr(entries.Data, static_cast<size_t>(entries.Count) * Sdk::EntryNode_Stride))
        return "; it can't be made to start at the host's first line " + std::to_string(want);
    uint8_t* node = entries.Data + static_cast<size_t>(want) * Sdk::EntryNode_Stride;
    uint32_t& fl = Field<uint32_t>(node, Sdk::DialogNode_Flags);
    s_primed = PrimedLE2{ conv, Field<int32_t>(conv, Sdk::Object_Index), res, want, starts.Data[0], Field<int32_t>(node, Sdk::DialogNode_ConditionalFunc), Field<int32_t>(node, Sdk::DialogNode_ConditionalParam),
                          fl & Sdk::DialogNode_bFireConditional, now, starts.Data, entries.Data };
    starts.Data[0] = want;
    Field<int32_t>(node, Sdk::DialogNode_ConditionalFunc) = -1;
    Field<int32_t>(node, Sdk::DialogNode_ConditionalParam) = -1;
    fl |= Sdk::DialogNode_bFireConditional;
    return "; it starts at the host's first line, " + std::to_string(want) + " (its own first start: " + std::to_string(s_primed.start) + "; the line's condition was " + std::to_string(s_primed.func) + ")";
}
#endif

void PortTalk::ClientTick(double now) {
    ClientVoteTick();
#if ME_GAME == 2
    if (s_primed.conv) {   // v0.21.308
        PortGame::ConvState c;
        if (PortGame::ReadConversation(c) && c.active && c.conv == s_primed.conv && c.entry >= 0)
            PrimedBack(("our copy began at entry " + std::to_string(c.entry) + ", asked for " + std::to_string(s_primed.entry)).c_str());
        else if (now - s_primed.atMs > 10000.0) PrimedBack("our copy didn't begin within 10 s");
    }
#endif
#if ME_GAME == 1
    PrimeTick(now);      // v0.21.301
    LateCopyTick(now);   // v0.21.289
#endif
    CatchUpTick(now);   // v0.19.68b (ME2)
    EntryCompareTick(now);   // ME2 v0.21.133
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
#if ME_GAME == 1
    if (haveConv && c.active && !c.ended && c.replies.size() >= 2 && c.selected < 0) DropOldPicks(c.resRef, c.entry);   // v0.21.300
#endif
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
#if ME_GAME == 1
    if (haveConv && c.active && !c.ended && !c.replies.empty() && c.selected < 0) {
        if (m_wheelSeenConv != c.conv || m_wheelSeenEntry != c.entry) { m_wheelSeenConv = c.conv; m_wheelSeenEntry = c.entry; m_wheelSeenMs = now; }
    } else {
        m_wheelSeenConv = nullptr;
    }
#endif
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
    // v0.21.293 (me1-qa 003571: our late copy of 891 started at its wheel, the host's pick was queued on it in the same ms, and ME1 ended
    // the conversation 16 ms later): a wheel is answered once it has been up 0.8 s
#if ME_GAME == 1
    if (m_wheelUpConv != c.conv || m_wheelUpEntry != c.entry) { m_wheelUpConv = c.conv; m_wheelUpEntry = c.entry; m_wheelUpMs = now; }
    // v0.21.384 (004439): m_wheelUpMs counts from the host's pick. Once the host's talk is over (that pick ended it), our squadmate comes back within a
    // second and the pick would be dropped: a wheel that has really been up 0.8 s is answered at once then; every other answer keeps its time
    const bool hostOver = !(m_state.active && m_state.conversationResRef == c.resRef);
    const bool lastPick = hostOver && m_wheelSeenConv == c.conv && m_wheelSeenEntry == c.entry && now - m_wheelSeenMs >= 800.0;
    if (now - m_wheelUpMs < 800.0 && !lastPick) return;
#endif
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
    // v0.21.287 (people session 19 Dec, #8; the user: "the client was already stuck ... for these long scenes it can leave them unable
    // to participate for a long time": Alex's copy of 303 waited at entry 0 from 21:39:16 to the end, 107 s, its pick dropped): our
    // wheel waiting 2.5 s at an entry the host already answered in this talk, while the host's talk goes on, takes that answer again
    if (m_wheelWaitResRef != c.resRef || m_wheelWaitEntry != c.entry) { m_wheelWaitResRef = c.resRef; m_wheelWaitEntry = c.entry; m_wheelWaitMs = now; }
    if (now - m_wheelWaitMs < 2500.0 || !m_state.active || m_state.conversationResRef != c.resRef || m_historyResRef != c.resRef) return;
    for (auto h = m_history.rbegin(); h != m_history.rend(); ++h) {
        if (h->entry != c.entry) continue;
        m_pending.push_back({ *h, now, true });
        m_wheelWaitMs = now;   // once per 2.5 s at most
        Log("PortTalk: catching up the host's conversation " + std::to_string(c.resRef) + ": our wheel waits at entry " + std::to_string(c.entry) +
            " which the host answered (#" + std::to_string(h->seq) + "); that pick is played again");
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
    // v0.21.280 (ME1): a vote cast on the other level that was on its way: its position is another reply here (Investigate = the first question)
    if (EngineBridge::NowMs() - m_voteLevelMs < 300.0) {
        Log("PortTalk: Player " + std::to_string(slot + 1) + "'s vote for reply " + std::to_string(p.reply + 1) + " came as our wheel changed level; ignored");
        return;
    }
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
            if (levelOnly) m_voteLevelMs = now;   // v0.21.280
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
            VoteTally tally;
            Voter who[kMaxPlayers] = {};
            for (uint8_t s = 1; s < kMaxPlayers; ++s) {
                FVector at;
                if (!net.IsSlotReady(s)) continue;
                // a lent player watches our scene and sends no position; otherwise its position came in the last 10 s
                const bool here = PortBorrow::Get().IsLent(s) || PortSquad::Get().RecentPosition(s, at, 10000.0);
                who[s] = here && PortScenes::Get().LiveTalkIsFor(s) ? Voter::Here : Voter::Away;
            }
            if (left <= 0.0) {
                tally = TallyVotes(m_votes, who, kMaxPlayers, m_voteCount, false);
                if (tally.voters == 0) m_voteGraceMs = -1;
                else if (m_voteGraceMs < 0) m_voteGraceMs = now;
                if (m_voteGraceMs >= 0 && now - m_voteGraceMs >= kVoteGraceMs) tally = TallyVotes(m_votes, who, kMaxPlayers, m_voteCount, true);
            } else {
                m_voteGraceMs = -1;
            }
            // v0.21.278 (user decision 27 Dec: "keep the box open at the end if the player has not yet submitted an answer"): while a player
            // hasn't voted the vote goes on (VoteTally.hpp has the rule): without a clock (voteSecondsLeft 0) while no vote is in, then kVoteGraceMs
            const bool late = left <= 0.0 && tally.next == VoteTally::Next::StayOpen;
            if (left > 0.0 || late) {
                p.voteOpen = 1;
                p.voteMask = m_voteMask;
                m_voteWaitMask = 0;
                for (uint8_t s = 1; s < kMaxPlayers; ++s) if (who[s] == Voter::Here) m_voteWaitMask |= static_cast<uint8_t>(1u << s);
                p.voteSecondsLeft = static_cast<uint8_t>(std::max(0.0, std::min(255.0, std::ceil(left))));
                if (late && m_voteGraceMs >= 0)
                    p.voteSecondsLeft = static_cast<uint8_t>(std::max(1.0, std::ceil((kVoteGraceMs - (now - m_voteGraceMs)) / 1000.0)));
                if (late && m_voteLateStartMs != m_voteStartMs) {
                    m_voteLateStartMs = m_voteStartMs;
                    Log("PortTalk: the vote's time is up with " + std::to_string(tally.voters) + " vote(s)" + "; it stays open for " +
                        std::to_string(tally.missing) + " player(s) who can still vote (once a vote is in, 10 s more; the host can pick any time)");
                }
            } else {
                m_voteDone = true;
                m_voteNoResult = false;
                const int best = tally.best, bestCount = tally.bestCount, voters = tally.voters;
                if (left < -0.5)
                    Log("PortTalk: the open vote is decided " + std::to_string(static_cast<int>(-left)) + " s after its time was up");
                if (tally.next != VoteTally::Next::Pick) {
                    m_voteNoResult = true;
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
        if (d.conversationResRef == m_myVoteResRef && d.currentEntry == m_myVoteEntry) m_levelSeenMs = EngineBridge::NowMs();   // v0.21.280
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
    if (m_armedVote >= 0 && m_myVote < 0 && EngineBridge::NowMs() - m_levelSeenMs >= 400.0) {   // v0.21.280: the host ignores votes just after a level change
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
        if (d.voteSecondsLeft > 0)   // v0.21.278: 0 = open without a clock: the box shows no time
            s.voteSecondsLeft = static_cast<float>(std::max(0.0, d.voteSecondsLeft - (EngineBridge::NowMs() - m_stateMs) / 1000.0));
        return;
    }
    if (m_voteEntry < 0 || !net.IsHost()) return;
    for (uint8_t p = 1; p < kMaxPlayers; ++p)
        if (m_votes[p] >= 0 && m_votes[p] < m_voteCount)
            s.voteLines.push_back(PortSquad::Get().PlayerName(p) + ": " + SafeString(m_voteText[m_votes[p]]));
    if (s.voteLines.empty() && !m_voteDone && m_state.voteOpen) {   // v0.21.280 (user decision 27 Dec)
        std::vector<std::string> names;
        for (uint8_t p = 1; p < kMaxPlayers; ++p) if ((m_voteWaitMask & (1u << p)) && net.IsSlotReady(p)) names.push_back(PortSquad::Get().PlayerName(p));
        const std::string line = VoteWaitingLine(names);
        if (line.empty()) return;   // nobody in the scene can answer: no box
        s.voteLines.push_back(line);
    }
    if (!m_voteDone && m_state.voteOpen && m_state.voteSecondsLeft > 0) {
        const double t = EngineBridge::NowMs();
        const double left = m_voteGraceMs >= 0 ? (kVoteGraceMs - (t - m_voteGraceMs)) / 1000.0
                                               : GameState::Get().Settings().voteSeconds.load() - (t - m_voteStartMs) / 1000.0;
        s.voteSecondsLeft = static_cast<float>(std::max(0.0, left));
    }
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
