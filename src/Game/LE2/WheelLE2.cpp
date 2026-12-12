// v0.21.78 (me2-qa 002361: the host was moved away from conversation 492's open wheel; the game dropped the conversation, the wheel stayed
// on both screens for over a minute; 001939: the same after we ended a client's leftover conversation).
//
// Why (ME2 dump, SFXGame.txt): only BioSFHandler_Conversation.Update (#18154) hides the wheel, with the panel's "HideWheel", and only
// while its m_bDisplayingWheel is still set. MassEffectGuiManager.HideConversationGui (#18550, which our own clean-ups call too) runs
// SetVisible(false) (#18196), which clears that flag and hides nothing: the next Update has nothing to do and the wheel stays drawn.
//
// So the flag is followed while a conversation runs. When the conversation goes while the flag was set, or within kFallMs of its fall
// (which can be the game's own HideWheel a moment before: a second one changes nothing we know of), the panel gets its HideWheel.
#include "WheelLE2.hpp"

#include <string>

#include "EngineBridge.hpp"
#include "Core/Log.hpp"
#include "SdkLayout.hpp"

namespace ME3Coop {
namespace WheelLE2 {

using namespace Sdk;

namespace {

constexpr double kFallMs = 1000.0;
constexpr double kLookMs = 500.0;      // how often the handler is asked for again
constexpr int kMaxLogs = 30;

const UObject* s_conv = nullptr;       // the conversation the flag was read in (compared only, never read)
UObject* s_handler = nullptr;
double s_lookMs = 0, s_fellMs = -1.0e9;
bool s_shown = false;
int s_logs = 0;

UObject* FindHandler() {
    EngineBridge& eb = EngineBridge::Get();
    UObject* pc = eb.PC();
    if (!pc || !eb.IsLiveObject(pc)) return nullptr;
    Parms::ObjectReturn r{};
    if (!eb.Call(pc, "GetScaleFormManager", "PlayerController", &r) || !r.ReturnValue) return nullptr;
    UObject* mgr = static_cast<UObject*>(r.ReturnValue);
    if (!eb.IsLiveObject(mgr) || !eb.IsA(mgr, "MassEffectGuiManager")) return nullptr;
    UObject* h = Field<UObject*>(mgr, GuiManager_ConversationHandler);
    return (h && eb.IsLiveObject(h) && eb.IsA(h, "BioSFHandler_Conversation")) ? h : nullptr;
}

void Hide(double now, bool flagSet) {
    EngineBridge& eb = EngineBridge::Get();
    UObject* h = FindHandler();
    UObject* panel = h ? Field<UObject*>(h, SFHandler_Panel) : nullptr;
    if (!panel || !eb.IsLiveObject(panel) || !eb.IsA(panel, "BioSFPanel")) {
        Log("WheelLE2: the conversation went with its reply wheel up, and there is no conversation panel any more (nothing to hide)");
        return;
    }
    static wchar_t s_name[] = L"HideWheel";
    Parms::InvokeMethod p{};
    p.sMethodName = { s_name, 10, 10 };   // with the terminating zero, as FStrings count
    const bool ok = eb.Call(panel, "InvokeMethod", "BioSFPanel", &p);
    Field<uint32_t>(h, ConvHandler_Flags) &= ~(ConvHandler_bDisplayingWheel | ConvHandler_bInvestigateSubMenu);
    COOP_EXPECT_MSG(ok, "V278.hidewheel", "the conversation panel's HideWheel call failed: the reply wheel may stay on the screen");
    if (s_logs < kMaxLogs) {
        ++s_logs;
        Log(std::string("WheelLE2: the conversation went ") +
            (flagSet ? "with its reply wheel up" : std::to_string(static_cast<int>(now - s_fellMs)) + " ms after its reply wheel went") +
            ": HideWheel " + (ok ? "sent" : "FAILED"));
    }
}

} // namespace

void Tick() {
    EngineBridge& eb = EngineBridge::Get();
    const double now = EngineBridge::NowMs();
    UObject* wi = eb.WorldInfo();
    if (!wi || !eb.IsA(wi, "BioWorldInfo")) { s_conv = nullptr; s_handler = nullptr; s_shown = false; s_fellMs = -1.0e9; return; }
    const UObject* conv = Field<UObject*>(wi, BioWorldInfo_CurrentConversation);
    if (conv != s_conv) {
        const bool had = s_conv != nullptr;
        if (had && !conv && (s_shown || now - s_fellMs < kFallMs)) Hide(now, s_shown);
        s_conv = conv;
        s_handler = nullptr;
        s_lookMs = 0;
        if (!conv) { s_shown = false; s_fellMs = -1.0e9; }
    }
    if (!conv) return;
    if (!s_handler || now >= s_lookMs || !eb.IsLiveObject(s_handler)) {
        s_lookMs = now + kLookMs;
        s_handler = FindHandler();
        if (!s_handler) return;
    }
    const bool shown = (Field<uint32_t>(s_handler, ConvHandler_Flags) & ConvHandler_bDisplayingWheel) != 0;
    if (s_shown && !shown) s_fellMs = now;
    s_shown = shown;
}

} // namespace WheelLE2
} // namespace ME3Coop
