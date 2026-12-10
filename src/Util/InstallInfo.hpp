#pragma once
// Installed DLC and mods (v0.6.0, roadmap stage 1 item 4).
//
// Every BioGame\DLC\<folder> with CookedPCConsole\Mount.dlc counts. ME3 LE ships all story and pack
// DLC, so a difference in an official folder means a damaged install (the stage 2 loadout-screen bug
// came from mismatched installs): the host rejects the client. Any other folder is a mod (ME3Tweaks
// installs DLC_MOD_* and others): a difference is a warning, or a rejection if the host requires
// matching mods. Mods carry a CRC32 of their PCConsoleTOC.bin so a different mod version shows too.
// Official TOCs are not compared (AutoTOC may rewrite them).
//
// CompareDlc/IsOfficialDlc are pure (ProtocolTests). InstalledDlc() reads the disk once (any
// non-engine thread is fine).

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <vector>

#include "Core/GameInfo.hpp"

namespace ME3Coop {

struct DlcInfo {
    std::string name;
    uint32_t tocCrc = 0;    // mods only; 0 for official folders or a missing TOC
};

// The official folders of each LE game 2.0.0.48602, as installed on the dev PC (Runt; ME3 2026-10-14, ME2
// 2026-10-17). LE1 has no official DLC folder: Bring Down the Sky and Pinnacle Station are in the base game.
inline bool IsOfficialDlc(const std::string& folder) {
#if ME_GAME == 3
    static const char* kOfficial[] = {
        "DLC_CON_APP01", "DLC_CON_DH1", "DLC_CON_END", "DLC_CON_GUN01", "DLC_CON_GUN02",
        "DLC_CON_PRO1", "DLC_CON_PRO2", "DLC_CON_PRO3", "DLC_CON_PRO4", "DLC_CON_PRO5", "DLC_CON_PRO6",
        "DLC_EXP_Pack001", "DLC_EXP_Pack002", "DLC_EXP_Pack003", "DLC_EXP_Pack003_Base",
        "DLC_HEN_PR", "DLC_METR_Patch01", "DLC_OnlinePassHidCE", "DLC_UPD_Patch01", "DLC_UPD_Patch02",
    };
#elif ME_GAME == 2
    static const char* kOfficial[] = {
        "DLC_00_Shared", "DLC_CER_01", "DLC_CER_02", "DLC_CER_Arc", "DLC_CON_Pack01", "DLC_CON_Pack02", "DLC_DHME1",
        "DLC_EXP_Part01", "DLC_EXP_Part02", "DLC_HEN_MT", "DLC_HEN_VT", "DLC_MCR_01", "DLC_MCR_03", "DLC_METR_Patch01",
        "DLC_PRE_Cerberus", "DLC_PRE_Collectors", "DLC_PRE_DA", "DLC_PRE_General", "DLC_PRE_Incisor", "DLC_PRE_Terminus",
        "DLC_PRO_Gulp01", "DLC_PRO_Pepper01", "DLC_PRO_Pepper02", "DLC_UNC_Hammer01", "DLC_UNC_Moment01", "DLC_UNC_Pack01",
        "DLC_UPD_Patch01", "DLC_UPD_Patch02", "DLC_UPD_Patch03",
    };
#else
    static const char* kOfficial[] = { "" };   // none (an empty name never matches a folder)
#endif
    for (const char* o : kOfficial) {
        if (!*o) continue;
        const size_t n = std::char_traits<char>::length(o);
        if (folder.size() != n) continue;
        bool same = true;
        for (size_t i = 0; i < n && same; ++i)
            same = std::tolower(static_cast<unsigned char>(folder[i])) == std::tolower(static_cast<unsigned char>(o[i]));
        if (same) return true;
    }
    return false;
}

struct DlcDiff {
    std::vector<std::string> officialMissing;   // host has it, client doesn't
    std::vector<std::string> officialExtra;     // client has it, host doesn't
    std::vector<std::string> modsMissing;       // host's mods the client lacks
    std::vector<std::string> modsExtra;         // client's mods the host lacks
    std::vector<std::string> modsDifferent;     // both have it, TOC differs
    bool OfficialMismatch() const { return !officialMissing.empty() || !officialExtra.empty(); }
    bool ModMismatch() const { return !modsMissing.empty() || !modsExtra.empty() || !modsDifferent.empty(); }

    // Short text for the overlay and the rejection reason (fits a 160-byte field).
    std::string Describe(size_t maxLen = 159) const {
        std::string s;
        auto add = [&](const char* label, const std::vector<std::string>& v) {
            if (v.empty()) return;
            if (!s.empty()) s += "; ";
            s += label;
            for (size_t i = 0; i < v.size(); ++i) s += (i ? ", " : " ") + v[i];
        };
        add("missing", officialMissing);
        add("extra", officialExtra);
        add("mods missing", modsMissing);
        add("extra mods", modsExtra);
        add("different mod versions", modsDifferent);
        if (s.size() > maxLen) s = s.substr(0, maxLen - 3) + "...";
        return s;
    }
};

inline DlcDiff CompareDlc(const std::vector<DlcInfo>& host, const std::vector<DlcInfo>& client) {
    auto lower = [](std::string x) {
        for (char& c : x) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return x;
    };
    auto find = [&](const std::vector<DlcInfo>& v, const std::string& name) -> const DlcInfo* {
        const std::string n = lower(name);
        for (const DlcInfo& d : v) if (lower(d.name) == n) return &d;
        return nullptr;
    };
    DlcDiff diff;
    for (const DlcInfo& h : host) {
        const DlcInfo* c = find(client, h.name);
        const bool official = IsOfficialDlc(h.name);
        if (!c) (official ? diff.officialMissing : diff.modsMissing).push_back(h.name);
        else if (!official && h.tocCrc != c->tocCrc) diff.modsDifferent.push_back(h.name);
    }
    for (const DlcInfo& c : client)
        if (!find(host, c.name)) (IsOfficialDlc(c.name) ? diff.officialExtra : diff.modsExtra).push_back(c.name);
    return diff;
}

// This game's DLC folders, sorted by name; read once.
const std::vector<DlcInfo>& InstalledDlc();

} // namespace ME3Coop
