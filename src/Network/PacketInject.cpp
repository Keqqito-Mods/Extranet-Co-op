#include "PacketInject.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <sstream>

#include "Util/Validation.hpp"
#include "PacketDefs.hpp"

namespace ME3Coop {

namespace {

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

struct Args {
    std::map<std::string, std::string> kv;
    bool Has(const char* k) const { return kv.count(k) != 0; }
    std::string Str(const char* k, const std::string& def = "") const {
        auto it = kv.find(k);
        return it == kv.end() ? def : it->second;
    }
    long Int(const char* k, long def) const {
        auto it = kv.find(k);
        return it == kv.end() ? def : std::strtol(it->second.c_str(), nullptr, 0);
    }
    float Float(const char* k, float def) const {
        auto it = kv.find(k);
        return it == kv.end() ? def : std::strtof(it->second.c_str(), nullptr);
    }
};

template <class T>
void Emit(const T& p, InjectSpec& out) {
    out.bytes.resize(sizeof(T));
    std::memcpy(out.bytes.data(), &p, sizeof(T));
}

SquadNameFn g_squadNames = nullptr;   // v0.21.29

bool SquadFromName(const std::string& name, SquadmateID& out) {
    if (g_squadNames) {   // v0.21.29: the running game's own table (the ports)
        uint8_t id = 0;
        if (Lower(name) == "none") { out = SquadmateID::None; return true; }
        if (g_squadNames(name, id)) { out = static_cast<SquadmateID>(id); return true; }
        char* e = nullptr;
        const long n = std::strtol(name.c_str(), &e, 10);
        if (e && *e == 0 && !name.empty() && n >= 0 && n <= 31) { out = static_cast<SquadmateID>(n); return true; }
        return false;
    }
    static const std::pair<const char*, SquadmateID> kNames[] = {
        { "none", SquadmateID::None }, { "garrus", SquadmateID::Garrus }, { "liara", SquadmateID::Liara },
        { "james", SquadmateID::James }, { "edi", SquadmateID::EDI }, { "javik", SquadmateID::Javik },
        { "ashley", SquadmateID::Ashley }, { "kaidan", SquadmateID::Kaidan }, { "tali", SquadmateID::Tali }, { "anderson", SquadmateID::Anderson },
    };
    const std::string n = Lower(name);
    for (const auto& e : kNames) if (n == e.first) { out = e.second; return true; }
    char* end = nullptr;
    const long v = std::strtol(n.c_str(), &end, 10);
    if (end && *end == 0 && !n.empty() && v >= 0 && v <= kSquadmateCount) { out = static_cast<SquadmateID>(v); return true; }
    return false;
}

bool ParseHex(const std::string& hex, std::vector<uint8_t>& out) {
    std::string h;
    for (char c : hex) if (!std::isspace(static_cast<unsigned char>(c))) h += c;
    if (h.empty() || h.size() % 2 != 0) return false;
    out.clear();
    for (size_t i = 0; i < h.size(); i += 2) {
        if (!std::isxdigit(static_cast<unsigned char>(h[i])) || !std::isxdigit(static_cast<unsigned char>(h[i + 1]))) return false;
        out.push_back(static_cast<uint8_t>(std::strtoul(h.substr(i, 2).c_str(), nullptr, 16)));
    }
    return true;
}

} // namespace

const char* InjectHelp() {
    return "inject vitals [slot=1] [downed=0|1] [health=] [healthmax=] [shields=] [shieldsmax=] [medigel=n] [bleed=seconds] (host -> sim client)\n"
           "inject revive [from=1] [target=0] [method=0|1]                                      (client -> sim host)\n"
           "inject claim [from=1] squad=<garrus|liara|...|none>                                 (client -> sim host)\n"
           "inject handshake [from=2] [name=] [protocol=] [version=] [password=] [dlc=self,-X,+Y[:crc]|none] (client -> sim host)\n"
           "inject roster [difficulty=0-4] [inmission=0|1] [special=0|1|2|6|19] [name0=Host] [name1=..] [claim1=garrus] [name2=..] [claim2=..] (host -> sim client)\n"
           "inject chat [from=1] [sender=Name] text=<rest of the line>                          (either direction)\n"
           "inject ping [from=1] [player=slot] [kind=0 spot|1 enemy|2 actor] x= y= z=          (either direction)\n"
           "inject stats [slot=1] [rtt=40] [loss=0.5] [snaps=10] [moves=30]                    (host -> sim client)\n"
           "inject transform [slot=0] [x= y= z= yaw=] (default: your own position)            (either direction)\n"
           "inject shot [from=1] [player=slot] [shots=3] [x= y= z=] (0,0,0 = straight ahead)   (either direction)\n"
           "inject melee [from=1] [action=62] [victim=<netid>]                                      (client -> sim host)\n"
           "inject vote [from=1] reply=1..16 conv=<resref> entry=<n> (from the host's 'vote open' line) (client -> sim host)\n"
           "inject plot [kind=bool|int|float] index=<id> [value=1]                                (host -> sim client)\n"
           "inject plotresync [from=1]                                                             (client -> sim host)\n"
           "inject claimresult [slot=1] [ok=1] [squad=none] [reason=Kaidan_left_the_squad]           (host -> sim client)\n"
           "inject enemyfire id=<net id> [shots=3] [x= y= z=]                          (host -> sim client, v0.17.0)\n"
           "inject fracture path=<FracturedStaticMeshActor path> x= y= z= [mx= my= mz=] [from=1]  (host -> sim client, v0.17.0; ME3 v0.18.73: client -> sim host)\n"
           "inject opstart path=<op path> [kind=1 matinee|2 conversation|3 op] [input=N] [count=1]   (host -> sim client, v0.17.0/v0.18.0)\n"
           "inject opbind op=<matinee path> group=<name> actor=<actor path> [class=] [x= y= z=]   (host -> sim client, v0.18.0)\n"
           "inject kismetuse path=<event path> [from=1] [count=1] [outputs=0] [press=1] [award=1] [hub=1] [originator=]   (client -> sim host, v0.18.0; hub v0.18.2)\n"
           "inject hubuse [result=0..7] [group=2] [hash=0] [what=talk_to_Traynor]                (host -> sim client, v0.18.2)\n"
           "inject hubscene [active=1] [watching=1] [mask=1] [speaker=Traynor]                     (host -> sim client, v0.18.2)\n"
           "inject hostmenu [where=0 game|1 main menu|2 character creation|3 can't save here]     (host -> sim client, v0.18.6)\n"
           "inject regenrules [delay=12] [refill=10]                                               (host -> sim client, v0.18.6)\n"
           "inject hitflash squad=<name> [type=SFXDamageType_Explosion]                           (host -> sim client, v0.18.10)\n"
           "inject learnpower [action=0 learn|1 remove|2 remove all] [power=<class path or name>]   (client -> sim host, v0.18.10)\n"
           "inject learnresult squad=<name> [action=0..5] [ok=1] [allowed=1] [max=2] [points=-1] [power=] [reason=]   (host -> sim client, v0.18.10)\n"
           "inject hostsaved [kind=1 loaded|2 saved] career=<folder> file=<Save_0004.pcsav> [size=] [crc=] (host -> sim client, v0.18.6)\n"
           "inject enemyreact id=<net id> action=<custom action id>                                (host -> sim client, v0.18.6)\n"
           "inject storyborrow [slot=1] [active=1] [squad=kaidan] [reason=Kismet:_SeqAct_AIMoveToActor]   (host -> sim client, v0.13.0)\n"
           "inject loadout [from=1] [group=0..5 weapon=<loadout name>]  (no group: send me the loadout)   (client -> sim host, v0.13.0)\n"
           "inject loadoutstate [squad=kaidan] [mask=17] [result=0|1|2] [cur0=..] [opt=0:SFXGameContent.SFXWeapon_AssaultRifle_Avenger,4:...]   (host -> sim client)\n"
           "inject purchase [from=1] store=<StoreGUIData path> [nested=<path>] item=<ItemClassName> [type=3]   (client -> sim host, v0.14.0; see `storeinfo`)\n"
           "inject intro [phase=1|2|0] [career=..] [file=ChapterSave.pcsav] [party=hench_garrus,hench_liara] [app=0,1]   (host -> sim client, v0.14.0; app v0.18.2)\n"
           "inject introready [from=1] [progress=0..3]                                            (client -> sim host, v0.14.0)\n"
           "inject dialogue [conv=3436] [entry=14] [replies=Yes|No] [open=1] [mask=3] [left=10] [votesec=10]   (host -> sim client, v0.15.0; '_' = space)\n"
           "inject takeback [from=1]                       (client -> sim host, v0.15.0: give my lent squadmate back)\n"
           "inject enemyinfoq [from=1] ids=<id,id,...>       (client -> sim host, v0.15.0: what are these enemies?)\n"
           "inject enemyinfo id=<netid> archetype=<path> [cls=] [source=<spawner path>] [spawner=1] [combat=1] [x= y= z= yaw=]   (host -> sim client, v0.15.0)\n"
           "inject purchaseresult [ok=1] [type=3] [price=..] [credits=..] [item=..] [reason=..]          (host -> sim client)\n"
           "inject galaxy [active=1|0] [cluster=..] [system=..] [planet=..] (no spaces in values) (host -> sim client)\n"
           "inject squadrank [from=1] power=<SFXPower_...> [evo=0|1|2]                            (client -> sim host)\n"
           "inject squadrankresult power=<SFXPower_...> [ok=1] [evo=0] [after=0] [reason=..]       (host -> sim client)\n"
           "inject squadup [from=1]                                                                (client -> sim host)\n"
           "inject squadresult [ok=1|0] [before=3] [after=0] [reason=..]                           (host -> sim client)\n"
           "inject extra archetype=<full path> [id=424242] [x= y= z= yaw=] (default: 2 m from you)  (host -> sim client)\n"
           "inject grab [slot=1] [active=1|0] [enemy=<netid>] [by=SFXPawn_Brute] [x= y= z=]        (host -> sim client)\n"
           "inject combo [det=0] [src=] [detpower=] [srcpower=] target=<netid> [x= y= z=] [effect=SFXGameEffect_PowerCombo_Biotic] (host -> sim client)\n"
           "inject powercastfx [caster=0] power=<Warp> [id=] [cmd=0 start|1 interrupt|2 buff on|3 buff off] [proj=0|1] [grenade=0|1] [detonate=0|1] [target=<netid>] [x= y= z=] (host -> sim client)\n"
           "inject modrequest [from=1] group=<0-5> weapon=<loadout name> [mod1=<class path>] [mod2=]           (client -> sim host)\n"
           "inject modresult [ok=1] [squad=garrus] group= weapon= [mod1=] [mod2=] [reason=]                     (host -> sim client)\n"
           "inject outfitrequest [from=1] id=<appearance id>                                                    (client -> sim host)\n"
           "inject outfitresult [ok=1] [squad=garrus] id=<appearance id> [reason=]                              (host -> sim client)\n"
           "inject pickup [from=1] [kind=1|2|3|4] hash=<from loot> [x= y= z=]                         (client -> sim host)\n"
           "inject pickuptaken [kind=1|2|3|4] hash=<from loot> [by=0] [x= y= z=]                       (host -> sim client)\n"
           "inject choice [kind=1] conv=<resref> [entry=] [paragon=1|0 or reply=N]                (host -> sim client)\n"
           "inject power [from=1] power=<SFXPower_...> [target=netid] [x= y= z=]                  (client -> sim host)\n"
           "inject powerresult [player=1] power=<SFXPower_...> [ok=1|0] [reason=..]             (host -> sim client)\n"
           "inject logreq [from=1]                                                        (client -> sim host)\n"
           "inject savereq [from=1]                                                    (client -> sim host)\n"
           "inject stream map=<our map> level=<package> state=hide|unload|show|load            (host -> sim client)\n"
           "inject hex [from=1] data=<hex, no spaces, type byte first>                           (either direction)";
}

void SetSquadNameResolver(SquadNameFn fn) { g_squadNames = fn; }

bool BuildInjectPacket(const std::string& line, InjectSpec& out, std::string& error) {
    std::istringstream in(line);
    std::string name;
    in >> name;
    name = Lower(name);
    Args a;
    std::string tok;
    // "text=" takes the rest of the line (chat messages contain spaces).
    const size_t textAt = line.find(" text=");
    std::string restText;
    if (textAt != std::string::npos) {
        restText = line.substr(textAt + 6);
        in.str(line.substr(0, textAt));
        in.clear();
        in >> name;
        name = Lower(name);
        a.kv["text"] = restText;
    }
    while (in >> tok) {
        const size_t eq = tok.find('=');
        if (eq == std::string::npos || eq == 0) { error = "expected key=value, got '" + tok + "'"; return false; }
        a.kv[Lower(tok.substr(0, eq))] = tok.substr(eq + 1);
    }
    const long from = a.Int("from", 1);
    if (from < 0 || from >= kMaxPlayers) { error = "from must be 0.." + std::to_string(kMaxPlayers - 1); return false; }
    out.fromSlot = static_cast<uint8_t>(from);
    out.bytes.clear();

    if (name == "vitals") {
        PlayerVitalsPacket p{};
        const long slot = a.Int("slot", 1);
        if (slot < 0 || slot >= kMaxPlayers) { error = "slot must be 0.." + std::to_string(kMaxPlayers - 1); return false; }
        p.count = 1;
        PlayerVitalsEntry& e = p.entries[0];
        e.playerIndex = static_cast<uint8_t>(slot);
        e.downed = a.Int("downed", 0) ? 1 : 0;
        e.healthMax = a.Float("healthmax", 500.0f);
        e.health = a.Float("health", e.downed ? 0.0f : e.healthMax);
        e.shieldsMax = a.Float("shieldsmax", 300.0f);
        e.shields = a.Float("shields", e.downed ? 0.0f : e.shieldsMax);
        p.hostMedigel = static_cast<int16_t>(a.Int("medigel", -1));            // protocol 412
        p.bleedOutTenths = static_cast<uint16_t>(a.Float("bleed", 0.0f) * 10.0f);   // seconds left
        Emit(p, out);
    } else if (name == "revive") {
        ReviveRequestPacket p{};
        p.playerIndex = out.fromSlot;
        p.targetSlot = static_cast<uint8_t>(a.Int("target", 0));
        p.method = static_cast<uint8_t>(a.Int("method", 0));
        Emit(p, out);
    } else if (name == "claim") {
        SelectSquadmateRequestPacket p{};
        if (!a.Has("squad") || !SquadFromName(a.Str("squad"), p.requestedSquadmate)) { error = "squad=<name> required (garrus, liara, james, edi, javik, ashley, kaidan, tali, none)"; return false; }
        Emit(p, out);
    } else if (name == "handshake") {
        HandshakeRequestPacket p{};
        p.protocolVersion = static_cast<uint32_t>(a.Int("protocol", ME3LE_COOP_PROTOCOL_VERSION));
        p.gameId = static_cast<uint8_t>(a.Int("game", GameInfo::kGameId));   // v0.16.0: game=1/2/3 (wrong-game test)
        if (a.Has("version")) CopyToField(p.versionString, a.Str("version"));     // v0.17.0: version=0.16.8 (mismatch test)
        CopyToField(p.playerName, a.Str("name", "Injected Player"));
        const std::string pw = a.Str("password");
        p.passwordHash = HashSessionPassword(pw.c_str());
        if (!a.Has("from")) out.fromSlot = 2;
        // dlc=self (default) | none | comma list; "-Name" drops a folder, "+Name[:crchex]" adds one.
        std::vector<std::pair<std::string, uint32_t>> dlc;
        std::string spec = a.Str("dlc", "self");
        std::stringstream items(spec);
        std::string item;
        while (std::getline(items, item, ',')) {
            if (item.empty()) continue;
            const std::string li = Lower(item);
            if (li == "self") { dlc.insert(dlc.end(), out.selfDlc.begin(), out.selfDlc.end()); continue; }
            if (li == "none") { dlc.clear(); continue; }
            const char op = item[0];
            std::string name = (op == '-' || op == '+') ? item.substr(1) : item;
            uint32_t crc = 0;
            const size_t colon = name.find(':');
            if (colon != std::string::npos) { crc = static_cast<uint32_t>(std::strtoul(name.substr(colon + 1).c_str(), nullptr, 16)); name.resize(colon); }
            const std::string ln = Lower(name);
            for (size_t i = 0; i < dlc.size(); ++i)
                if (Lower(dlc[i].first) == ln) { dlc.erase(dlc.begin() + static_cast<long>(i)); break; }
            if (op != '-') dlc.emplace_back(name, crc);
        }
        for (const auto& d : dlc) {
            if (p.dlcCount >= kMaxDlcEntries) { p.dlcTruncated = 1; break; }
            CopyToField(p.dlc[p.dlcCount].name, d.first);
            p.dlc[p.dlcCount].tocCrc = d.second;
            ++p.dlcCount;
        }
        Emit(p, out);
    } else if (name == "roster") {
        SquadRosterResponsePacket p{};
        p.inMission = a.Int("inmission", 0) ? 1 : 0;
        const long d = a.Int("difficulty", 0xFF);
        p.hostDifficulty = static_cast<uint8_t>(d < 0 || d > 255 ? 0xFF : d);
        p.hostSpecialMode = static_cast<uint8_t>(a.Int("special", 0) & 0xFF);   // protocol 419
        p.slotConnected[0] = 1;
        // protocol 413: name0..2, claim1..2 (squad names); a named or claimed slot counts as connected.
        for (uint8_t s = 0; s < kMaxPlayers; ++s) {
            const std::string nk = "name" + std::to_string(s), ck = "claim" + std::to_string(s);
            if (a.Has(nk.c_str())) { CopyToField(p.playerNames[s], a.Str(nk.c_str())); p.slotConnected[s] = 1; }
            if (s > 0 && a.Has(ck.c_str())) {
                if (!SquadFromName(a.Str(ck.c_str()), p.claimedByPlayer[s])) { error = ck + "=<squad name>"; return false; }
                p.slotConnected[s] = 1;
            }
        }
        Emit(p, out);
    } else if (name == "chat") {
        ChatMessagePacket p{};
        p.playerIndex = out.fromSlot;
        CopyToField(p.senderName, a.Str("sender"));          // only meaningful host -> client
        if (a.Str("text").empty()) { error = "text=<message> required (rest of the line)"; return false; }
        CopyToField(p.text, a.Str("text"));
        Emit(p, out);
    } else if (name == "ping") {
        PingMarkerPacket p{};
        p.playerIndex = static_cast<uint8_t>(a.Int("player", out.fromSlot));
        p.kind = static_cast<uint8_t>(a.Int("kind", 0));
        p.x = a.Float("x", 0.0f); p.y = a.Float("y", 0.0f); p.z = a.Float("z", 0.0f);
        Emit(p, out);
    } else if (name == "stats") {
        // One row for the host and one for slot 1: rtt=, loss= (percent), snaps=, moves=.
        ConnectionStatsPacket p{};
        p.count = 2;
        p.entries[0].playerIndex = 0;
        p.entries[0].snapshotsPerSec = static_cast<uint8_t>(a.Int("snaps", 10));
        p.entries[1].playerIndex = static_cast<uint8_t>(a.Int("slot", 1));
        p.entries[1].rttMs = static_cast<uint16_t>(a.Int("rtt", 40));
        p.entries[1].lossPermille = static_cast<uint16_t>(a.Float("loss", 0.0f) * 10.0f);
        p.entries[1].snapshotsPerSec = p.entries[0].snapshotsPerSec;
        p.entries[1].transformsPerSec = static_cast<uint8_t>(a.Int("moves", 30));
        Emit(p, out);
    } else if (name == "transform") {
        // A player's position (host -> sim client: slot 0 = the host's Shepard). Each build gets the
        // next sequence number and a sender time 33 ms later, as a real 30 Hz stream would.
        static uint32_t s_seq = 0;
        PawnTransformPacket p{};
        p.playerIndex = static_cast<uint8_t>(a.Int("slot", 0));
        p.sequence = ++s_seq;
        p.senderTimeMs = s_seq * 33u;
        if (!a.Has("x") && !out.haveSelfPos) { error = "x= y= z= required (no own position known)"; return false; }
        p.posX = a.Float("x", out.selfPos[0]); p.posY = a.Float("y", out.selfPos[1]); p.posZ = a.Float("z", out.selfPos[2]);
        p.yaw = static_cast<int32_t>(a.Int("yaw", out.selfYaw));
        p.aimYaw = p.yaw;
        p.movementFlags = static_cast<uint16_t>(a.Int("flags", 0));   // e.g. flags=16384: MovementFlags::OwnVehicle (ME2 511)
        Emit(p, out);
    } else if (name == "shot") {
        // n shots at a hit location (host -> sim client: player=0 is the host's Shepard).
        ShotFiredPacket p{};
        p.playerIndex = static_cast<uint8_t>(a.Int("player", out.fromSlot));
        const long n = a.Int("shots", 3);
        if (n < 1 || n > 32) { error = "shots=1..32"; return false; }
        p.shots = static_cast<uint8_t>(n);
        p.hitX = a.Float("x", 0.0f); p.hitY = a.Float("y", 0.0f); p.hitZ = a.Float("z", 0.0f);
#if ME_COOP_SHOT_TARGET
        p.targetNetID = static_cast<uint32_t>(a.Int("target", 0));   // C2: with rx= ry= rz=, the hit relative to it
        p.relX = static_cast<int16_t>(a.Int("rx", 0)); p.relY = static_cast<int16_t>(a.Int("ry", 0)); p.relZ = static_cast<int16_t>(a.Int("rz", 0));
#endif
        Emit(p, out);
    } else if (name == "power") {
        // v0.7.0 item 20: a client's cast for the host to repeat (client -> sim host).
        PowerCastRequestPacket p{};
        if (!a.Has("power")) { error = "power=<power name> required (e.g. SFXPower_Overload)"; return false; }
        CopyToField(p.powerName, a.Str("power"));
        p.targetNetID = static_cast<uint32_t>(a.Int("target", 0));
        p.targetX = a.Float("x", 0.0f); p.targetY = a.Float("y", 0.0f); p.targetZ = a.Float("z", 0.0f);
        Emit(p, out);
    } else if (name == "powerresult") {
        // v0.7.0 item 20: the host's answer to a cast (host -> sim client).
        PowerCastResultPacket p{};
        p.playerIndex = static_cast<uint8_t>(a.Int("player", 1));
        p.success = a.Int("ok", 1) ? 1 : 0;
        CopyToField(p.powerName, a.Str("power"));
        CopyToField(p.reason, a.Has("reason") ? a.Str("reason") : std::string(p.success ? "" : "Refused (probe)"));
        Emit(p, out);
    } else if (name == "choice") {
        // v0.8.0 item 23: a host conversation choice (host -> sim client). kind 1 = interrupt (reply 1
        // paragon, 0 renegade), kind 2 = reply node after `entry`.
        DialogueChoicePacket p{};
        const long kind = a.Int("kind", 1);
        if (kind < 0 || kind > 2) { error = "kind=0|1|2"; return false; }
        p.kind = static_cast<uint8_t>(kind);
        p.conversationResRef = static_cast<int32_t>(a.Int("conv", 0));
        p.entry = static_cast<int32_t>(a.Int("entry", -1));
        p.reply = static_cast<int32_t>(a.Int("reply", a.Int("paragon", 1)));
        p.seq = static_cast<uint16_t>(a.Int("seq", 900));
        Emit(p, out);
    } else if (name == "vote") {
        // v0.10.0: a client's vote on the host's wheel (client -> sim host). reply is 1-based like the keys.
        DialogueVotePacket p{};
        const long r = a.Int("reply", 1);
        if (r < 1 || r > kMaxDialogueReplies) { error = "reply=1..16"; return false; }
        p.reply = static_cast<uint8_t>(r - 1);
        p.conversationResRef = static_cast<int32_t>(a.Int("conv", 0));
        p.entry = static_cast<int32_t>(a.Int("entry", -1));
        Emit(p, out);
    } else if (name == "plot") {
        // v0.9.0 (5.3): one plot value from the host (host -> sim client). kind=bool|int|float.
        PlotDeltaPacket p{};
        const std::string kind = a.Str("kind", "bool");
        p.kind = kind == "int" ? PlotKind::Int : kind == "float" ? PlotKind::Float : PlotKind::Bool;
        if (!a.Has("index")) { error = "index=<plot id> required"; return false; }
        p.count = 1;
        p.entries[0].index = static_cast<int32_t>(a.Int("index", 0));
        if (p.kind == PlotKind::Float) { const float f = a.Float("value", 0.0f); memcpy(&p.entries[0].value, &f, sizeof(f)); }
        else p.entries[0].value = static_cast<int32_t>(a.Int("value", 1));
        Emit(p, out);
    } else if (name == "stream") {
        // v0.18.24 (overnight O2: S5 couldn't be tested from the relay): one host streaming entry (host -> sim client).
        // map=<our persistent map> level=<package> state=hide|unload|show|load
        const std::string map = a.Str("map", ""), level = a.Str("level", ""), state = Lower(a.Str("state", "unload"));
        if (map.empty() || level.empty() || (state != "hide" && state != "unload" && state != "show" && state != "load")) {
            error = "map=<our persistent map> level=<package> state=hide|unload|show|load"; return false;
        }
        SubLevelStreamingHeader h{};
        h.count = 1;
        CopyToField(h.mapName, map);
        SubLevelEntry e{};
        CopyToField(e.packageName, level);
        e.shouldBeLoaded = (state == "hide" || state == "show" || state == "load") ? 1 : 0;
        e.shouldBeVisible = state == "show" ? 1 : 0;
        out.bytes.resize(sizeof(h) + sizeof(e));
        memcpy(out.bytes.data(), &h, sizeof(h));
        memcpy(out.bytes.data() + sizeof(h), &e, sizeof(e));
    } else if (name == "plotresync") {
        Emit(PlotResyncRequestPacket{}, out);      // client -> sim host
    } else if (name == "claimresult") {
        // v0.9.0 (5.2): the host's answer to a claim, or the host releasing it (host -> sim client).
        SelectSquadmateResponsePacket p{};
        p.playerIndex = static_cast<uint8_t>(a.Int("slot", 1));
        p.success = a.Int("ok", 1) ? 1 : 0;
        if (a.Has("squad") && !SquadFromName(a.Str("squad"), p.assignedSquadmate)) { error = "squad=<name|none>"; return false; }
        std::string why = a.Str("reason", "");
        std::replace(why.begin(), why.end(), '_', ' ');   // values can't hold spaces
        CopyToField(p.reason, why);
        Emit(p, out);
    } else if (name == "enemyfire") {
        // v0.17.0 (protocol 430): a host enemy fired (host -> sim client). id = its net id (see `enemycensus`).
        EnemyFirePacket p{};
        p.count = 1;
        p.entries[0].netID = static_cast<uint32_t>(std::strtoul(a.Str("id", "0").c_str(), nullptr, 10));
        p.entries[0].shots = static_cast<uint8_t>(a.Int("shots", 3));
        p.entries[0].hitX = a.Float("x", 0); p.entries[0].hitY = a.Float("y", 0); p.entries[0].hitZ = a.Float("z", 0);
        if (!p.entries[0].netID) { error = "id=<enemy net id>"; return false; }
        Emit(p, out);
    } else if (name == "fracture") {
        // v0.17.0 (protocol 430): a fractured mesh broke on the host (host -> sim client).
        FractureHitPacket p{};
        const std::string path = a.Str("path", "");
        if (path.empty()) { error = "path=<FracturedStaticMeshActor path>"; return false; }
        CopyToField(p.path, path);
        p.pathHash = Fnv1a32(p.path);
        p.hitX = a.Float("x", 0); p.hitY = a.Float("y", 0); p.hitZ = a.Float("z", 0);
        p.momX = a.Float("mx", 0); p.momY = a.Float("my", 0); p.momZ = a.Float("mz", 500);
        Emit(p, out);
    } else if (name == "opstart") {
        // v0.17.0 (protocol 430): the host started a cutscene matinee or a conversation op (host -> sim client).
        KismetOpStartPacket p{};
        const int kind = a.Int("kind", 1);
        p.kind = kind == 2 ? KismetOpKind::Conversation : kind == 3 ? KismetOpKind::Op : kind == 5 ? KismetOpKind::EnemyLoop : KismetOpKind::Matinee;
        p.inputIndex = static_cast<uint8_t>(a.Int("input", kOpInputUnknown));   // v0.18.0 (protocol 431)
        p.hostActivateCount = a.Int("count", 1);
        const std::string path = a.Str("path", "");
        if (path.empty()) { error = "path=<full op path>"; return false; }
        CopyToField(p.path, path);
        p.pathHash = Fnv1a32(p.path);
        Emit(p, out);
    } else if (name == "kismetuse") {
        // v0.18.0: a client's use (client -> sim host). press=1: a Use press; award=1 (protocol 431): only the item awards.
        KismetUseRequestPacket p{};
        const std::string path = a.Str("path", "");
        if (path.empty()) { error = "path=<SeqEvent_Used path>"; return false; }
        CopyToField(p.path, path);
        p.pathHash = Fnv1a32(p.path);
        CopyToField(p.originator, a.Str("originator", ""));
        p.triggerCount = a.Int("count", 1);
        p.outputMask = static_cast<uint32_t>(a.Int("outputs", 0));
        p.flags = static_cast<uint8_t>((a.Int("press", 0) ? kUseFlagPress : 0) | (a.Int("award", 0) ? kUseFlagAward : 0) |
                                       (a.Int("hub", 0) ? kUseFlagHub : 0));   // v0.18.2 (protocol 433)
        Emit(p, out);
    } else if (name == "hubuse") {
        // v0.18.2 (protocol 433, P6.3): the host's answer to our hub use (host -> sim client). what= uses '_' for spaces.
        HubUseResultPacket p{};
        const long r = a.Int("result", HubUseResultCode::Accepted), g = a.Int("group", HubUseGroup::Story);
        if (r < 0 || r > 7 || g < 1 || g > 3) { error = "result=0..7 group=1..3"; return false; }
        p.result = static_cast<uint8_t>(r);
        p.group = static_cast<uint8_t>(g);
        p.pathHash = static_cast<uint32_t>(std::strtoul(a.Str("hash", "0").c_str(), nullptr, 10));
        std::string what = a.Str("what", "talk to Traynor");
        std::replace(what.begin(), what.end(), '_', ' ');
        CopyToField(p.what, what);
        Emit(p, out);
    } else if (name == "hubscene") {
        // v0.18.2 (protocol 433, P6.4): the host's hub scene started / ended (host -> sim client).
        HubScenePacket p{};
        p.active = a.Int("active", 1) ? 1 : 0;
        p.watching = a.Int("watching", 1) ? 1 : 0;
        const long mask = a.Int("mask", 1);
        if (mask < 0 || mask > 255) { error = "mask=0..255"; return false; }
        p.watcherMask = static_cast<uint8_t>(mask);
        std::string who = a.Str("speaker", "Traynor");
        std::replace(who.begin(), who.end(), '_', ' ');
        CopyToField(p.speaker, who);
        Emit(p, out);
    } else if (name == "opbind") {
        // v0.18.0 (protocol 431): a host matinee group's actor (host -> sim client). op=<matinee path> group=<name> actor=<path>
        KismetOpBindPacket p{};
        const std::string op = a.Str("op", ""), group = a.Str("group", ""), actor = a.Str("actor", "");
        if (op.empty() || group.empty() || actor.empty()) { error = "op=<matinee path> group=<group> actor=<actor path> [class=] [x= y= z=]"; return false; }
        p.opPathHash = Fnv1a32(op.c_str());
        CopyToField(p.groupName, group);
        CopyToField(p.actorPath, actor);
        CopyToField(p.actorClass, a.Str("class", ""));
        p.posX = a.Float("x", 0); p.posY = a.Float("y", 0); p.posZ = a.Float("z", 0);
        if (a.Int("shown", 0)) p.flags |= kOpBindHostShown;   // protocol 445 (v0.18.22, S6)
        Emit(p, out);
    } else if (name == "storyborrow") {
        // v0.13.0 (stage 9 §1): the host lends a player's squadmate to its story, or gives it back (host -> sim client).
        StoryBorrowPacket p{};
        p.slot = static_cast<uint8_t>(a.Int("slot", 1));
        if (p.slot == 0 || p.slot >= kMaxPlayers) { error = "slot=1|2"; return false; }
        p.active = a.Int("active", 1) ? 1 : 0;
        if (a.Has("squad") && !SquadFromName(a.Str("squad"), p.squadmate)) { error = "squad=<name>"; return false; }
        std::string why = a.Str("reason", "probe");
        std::replace(why.begin(), why.end(), '_', ' ');   // values can't hold spaces
        CopyToField(p.reason, why);
        Emit(p, out);
    } else if (name == "dialogue") {
        // v0.15.0 (3-player session fix 8): the host's conversation and vote state (host -> sim client).
        // replies=a|b|c ('_' = space), open=1 (the host's vote is open), mask= (replies on the host's wheel), left= seconds.
        DialogueStatePacket p{};
        p.active = a.Int("active", 1) ? 1 : 0;
        p.conversationResRef = static_cast<int32_t>(a.Int("conv", 3436));
        p.currentEntry = static_cast<int32_t>(a.Int("entry", 14));
        p.voteSeconds = static_cast<uint8_t>(std::max(0L, std::min(60L, a.Int("votesec", 10))));
        std::string replies = a.Str("replies", "Yes|No");
        std::replace(replies.begin(), replies.end(), '_', ' ');
        size_t pos = 0;
        while (p.numReplies < kMaxDialogueReplies) {
            const size_t bar = replies.find('|', pos);
            CopyToField(p.replies[p.numReplies++], replies.substr(pos, bar == std::string::npos ? std::string::npos : bar - pos));
            if (bar == std::string::npos) break;
            pos = bar + 1;
        }
        p.voteOpen = a.Int("open", 1) ? 1 : 0;
        const long mask = a.Int("mask", (1L << p.numReplies) - 1);
        if (mask < 0 || mask > 65535) { error = "mask=0..65535"; return false; }   // v0.18.70 (protocol 450): 16 bits
        p.voteMask = static_cast<uint16_t>(mask);
        p.voteSecondsLeft = static_cast<uint8_t>(std::max(0L, std::min(255L, a.Int("left", 10))));
        Emit(p, out);
    } else if (name == "takeback") {
        // v0.15.0 (3-player session fix 1): "Take my squadmate back" (client -> sim host).
        Emit(StoryTakeBackPacket{}, out);
    } else if (name == "enemyinfoq") {
        // v0.15.0 (fix 2): a client asks about host enemies it has no match for (client -> sim host).
        EnemyInfoRequestPacket p{};
        std::string ids = a.Str("ids", "");
        size_t pos = 0;
        while (!ids.empty() && pos <= ids.size() && p.count < kMaxEnemyInfoIds) {
            const size_t comma = ids.find(',', pos);
            const std::string one = ids.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
            if (!one.empty()) p.ids[p.count++] = static_cast<uint32_t>(std::strtoul(one.c_str(), nullptr, 10));
            if (comma == std::string::npos) break;
            pos = comma + 1;
        }
        if (p.count == 0) { error = "ids=<id,id,...> required"; return false; }
        Emit(p, out);
    } else if (name == "enemyinfo") {
        // v0.15.0 (fix 2): the host's answer about one enemy (host -> sim client).
        EnemyInfoPacket p{};
        if (!a.Has("id")) { error = "id=<netid> required"; return false; }
        p.netID = static_cast<uint32_t>(std::strtoul(a.Str("id").c_str(), nullptr, 10));
        p.flags = static_cast<uint8_t>((a.Int("spawner", a.Has("source") ? 1 : 0) ? EnemyInfoFlags::FromSpawner : 0) |
                                       (a.Int("combat", 1) ? EnemyInfoFlags::Combat : 0) | (a.Int("unknown", 0) ? EnemyInfoFlags::Unknown : 0));
        p.spawnerActivations = static_cast<int32_t>(a.Int("activations", 1));
        p.x = a.Float("x", out.selfPos[0] + 300.0f); p.y = a.Float("y", out.selfPos[1]); p.z = a.Float("z", out.selfPos[2]);
        p.yaw = static_cast<int32_t>(a.Int("yaw", 0));
        CopyToField(p.cls, a.Str("cls", ""));
        CopyToField(p.archetype, a.Str("archetype", ""));
        CopyToField(p.source, a.Str("source", ""));
        Emit(p, out);
    } else if (name == "intro") {
        // v0.14.0 (stage 9 F3): the host's squad screen (host -> sim client). phase=1 career/file, phase=2 party=a,b, phase=0.
        IntroStatePacket p{};
        const long ph = a.Int("phase", 1);
        if (ph < 0 || ph > 2) { error = "phase=0|1|2"; return false; }
        p.phase = static_cast<uint8_t>(ph);
        CopyToField(p.careerFolder, a.Str("career", ""));
        CopyToField(p.saveFileName, a.Str("file", "ChapterSave.pcsav"));
        const std::string party = a.Str("party", "");
        const size_t comma = party.find(',');
        CopyToField(p.party[0], party.substr(0, comma));
        if (comma != std::string::npos) CopyToField(p.party[1], party.substr(comma + 1));
        // v0.18.2 (protocol 433, P8): app=<outfit>,<outfit>: the host's appearance plot values (-1 = unknown).
        const std::string app = a.Str("app", "");
        if (!app.empty()) {
            const size_t c2 = app.find(',');
            p.appearance[0] = static_cast<int32_t>(std::strtol(app.substr(0, c2).c_str(), nullptr, 10));
            if (c2 != std::string::npos) p.appearance[1] = static_cast<int32_t>(std::strtol(app.substr(c2 + 1).c_str(), nullptr, 10));
        }
        Emit(p, out);
    } else if (name == "introready") {
        // v0.14.0: a client's progress towards the squad screen (client -> sim host). 0 gave up, 1 loading, 2 at screen, 3 launched, 4 in the mission.
        IntroReadyPacket p{};
        const long pr = a.Int("progress", 2);
        if (pr < 0 || pr > 4) { error = "progress=0..4"; return false; }
        p.progress = static_cast<uint8_t>(pr);
        Emit(p, out);
    } else if (name == "purchase") {
        // v0.14.0 (stage 9 F1): a client buys a store item (client -> sim host). type = EItemType number.
        PurchaseRequestPacket p{};
        if (!a.Has("store") || !a.Has("item")) { error = "store=<StoreGUIData path> item=<ItemClassName> required"; return false; }
        const long t = a.Int("type", 3);
        if (t < 0 || t > 18) { error = "type=0..18 (EItemType: 0 mod, 3 weapon, 4 weapon upgrade, ...)"; return false; }
        p.itemType = static_cast<uint8_t>(t);
        CopyToField(p.store, a.Str("store"));
        CopyToField(p.nestedStore, a.Str("nested", ""));
        CopyToField(p.item, a.Str("item"));
        Emit(p, out);
    } else if (name == "purchaseresult") {
        // v0.14.0: the host's answer (host -> sim client).
        PurchaseResultPacket p{};
        p.ok = a.Int("ok", 1) ? 1 : 0;
        p.itemType = static_cast<uint8_t>(std::max(0L, std::min(18L, a.Int("type", 3))));
        p.price = static_cast<int32_t>(a.Int("price", 0));
        p.creditsAfter = static_cast<int32_t>(a.Int("credits", -1));
        CopyToField(p.item, a.Str("item", ""));
        std::string why = a.Str("reason", "");
        std::replace(why.begin(), why.end(), '_', ' ');
        CopyToField(p.reason, why);
        Emit(p, out);
    } else if (name == "loadout") {
        // v0.13.0 (stage 9 §3): a client asks for a weapon in one group, or (no group) for its loadout (client -> sim host).
        LoadoutRequestPacket p{};
        if (a.Has("group")) {
            const long g = a.Int("group", 0);
            if (g < 0 || g >= kLoadoutGroups) { error = "group=0..5"; return false; }
            if (!a.Has("weapon")) { error = "weapon=<loadout name> required with group"; return false; }
            p.group = static_cast<uint8_t>(g);
            CopyToField(p.weapon, a.Str("weapon"));
        }
        Emit(p, out);
    } else if (name == "loadoutstate") {
        // v0.13.0: the host's answer (host -> sim client): squad, mask (bits), result 0/1/2, cur0..cur5, opt=<group>:<name>,...
        LoadoutStatePacket p{};
        if (a.Has("squad") && !SquadFromName(a.Str("squad"), p.squadmate)) { error = "squad=<name>"; return false; }
        p.allowedMask = static_cast<uint8_t>(a.Int("mask", 0x11) & 0x3F);
        p.result = static_cast<uint8_t>(std::max(0L, std::min(2L, a.Int("result", 0))));
        std::string why = a.Str("reason", "");
        std::replace(why.begin(), why.end(), '_', ' ');
        CopyToField(p.reason, why);
        for (int g = 0; g < kLoadoutGroups; ++g) CopyToField(p.current[g], a.Str(("cur" + std::to_string(g)).c_str(), ""));
        std::string opts = a.Str("opt", "");
        size_t at = 0;
        while (!opts.empty() && at <= opts.size() && p.optionCount < kMaxLoadoutOptions) {
            const size_t comma = opts.find(',', at);
            const std::string item = opts.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
            const size_t colon = item.find(':');
            if (colon == std::string::npos || colon == 0) { error = "opt=<group>:<name>,..."; return false; }
            LoadoutOptionWire& o = p.options[p.optionCount++];
            o.group = static_cast<uint8_t>(std::max(0, std::min(kLoadoutGroups - 1, std::atoi(item.substr(0, colon).c_str()))));
            CopyToField(o.weapon, item.substr(colon + 1));
            if (comma == std::string::npos) break;
            at = comma + 1;
        }
        Emit(p, out);
    } else if (name == "galaxy") {
        // v0.8.0 item 29: where the host is on the galaxy map (host -> sim client); active=0 = closed.
        GalaxyStatePacket p{};
        // v0.18.115: active=2/3/4 = flying, orbiting, scanning (kGalaxy*); other non-zero values = 1
        const int act = a.Int("active", 1);
        p.active = act >= kGalaxyOff && act <= kGalaxyScanning ? static_cast<uint8_t>(act) : kGalaxyOn;
        CopyToField(p.cluster, a.Str("cluster", "Arcturus Stream"));
        CopyToField(p.system, a.Str("system", ""));
        CopyToField(p.planet, a.Str("planet", ""));
        Emit(p, out);
    } else if (name == "squadrank") {
        // v0.10.0: a client buys one rank (client -> sim host).
        SquadRankRequestPacket p{};
        if (!a.Has("power")) { error = "power=<SFXPower_...> required"; return false; }
        CopyToField(p.power, a.Str("power"));
        p.evo = static_cast<uint8_t>(std::max(0L, std::min(2L, a.Int("evo", 0))));
        Emit(p, out);
    } else if (name == "squadrankresult") {
        // v0.10.0: the host's answer (host -> sim client).
        SquadRankResultPacket p{};
        p.ok = a.Int("ok", 1) ? 1 : 0;
        p.evo = static_cast<uint8_t>(std::max(0L, std::min(2L, a.Int("evo", 0))));
        p.pointsAfter = static_cast<int32_t>(a.Int("after", 0));
        CopyToField(p.power, a.Str("power", ""));
        CopyToField(p.reason, a.Str("reason", ""));
        Emit(p, out);
    } else if (name == "squadup") {
        // v0.8.0 item 25: a client asks the host to auto-level its squadmate (client -> sim host).
        Emit(SquadUpgradeRequestPacket{}, out);
    } else if (name == "squadresult") {
        // v0.8.0 item 25: the host's answer (host -> sim client).
        SquadUpgradeResultPacket p{};
        p.ok = a.Int("ok", 1) ? 1 : 0;
        p.pointsBefore = static_cast<int32_t>(a.Int("before", 3));
        p.pointsAfter = static_cast<int32_t>(a.Int("after", 0));
        CopyToField(p.reason, a.Str("reason", p.ok ? "" : "probe"));
        Emit(p, out);
    } else if (name == "extra") {
        // v0.8.0 item 30: a host extra enemy (host -> sim client); archetype= full path (from extraenemy).
        ExtraEnemyPacket p{};
        if (!a.Has("archetype")) { error = "archetype=<full path> required"; return false; }
        p.netID = static_cast<uint32_t>(std::strtoul(a.Str("id", "424242").c_str(), nullptr, 10));
        p.x = a.Float("x", out.selfPos[0] + 200.0f); p.y = a.Float("y", out.selfPos[1]); p.z = a.Float("z", out.selfPos[2]);
        p.yaw = static_cast<int32_t>(a.Int("yaw", 0));
        CopyToField(p.archetype, a.Str("archetype"));
        Emit(p, out);
    } else if (name == "melee") {
        // v0.8.0 item 27: a client's melee (client -> sim host).
        MeleeActionPacket p{};
        const long act = a.Int("action", 62);
        if (act < 0 || act > 255) { error = "action=0..255"; return false; }
        p.action = static_cast<uint8_t>(act);
        p.victimNetID = static_cast<uint32_t>(std::strtoul(a.Str("victim", "0").c_str(), nullptr, 10));
        Emit(p, out);
    } else if (name == "grab") {
        // v0.8.0 item 27: the host says our squadmate is grabbed (host -> sim client). active=0 releases.
        SyncGrabPacket p{};
        p.slot = static_cast<uint8_t>(a.Int("slot", 1));
        p.active = a.Int("active", 1) ? 1 : 0;
        p.enemyNetID = static_cast<uint32_t>(std::strtoul(a.Str("enemy", "0").c_str(), nullptr, 10));
        p.x = a.Float("x", out.selfPos[0]); p.y = a.Float("y", out.selfPos[1]); p.z = a.Float("z", out.selfPos[2]);
        CopyToField(p.enemyClass, a.Str("by", "SFXPawn_Brute"));
        Emit(p, out);
    } else if (name == "combo") {
        // v0.8.0 item 24: a host combo to replay (host -> sim client). det/src: 0 Shepard, 1-8 squadmate.
        PowerComboFxPacket p{};
        p.detonator = static_cast<uint8_t>(a.Int("det", 0));
        p.source = static_cast<uint8_t>(a.Int("src", p.detonator));
        p.detonatorPowerID = static_cast<uint8_t>(a.Int("detpower", 0));
        p.sourcePowerID = static_cast<uint8_t>(a.Int("srcpower", 0));
        p.targetNetID = static_cast<uint32_t>(std::strtoul(a.Str("target", "0").c_str(), nullptr, 10));
        p.hitX = a.Float("x", 0.0f); p.hitY = a.Float("y", 0.0f); p.hitZ = a.Float("z", 0.0f);
        CopyToField(p.effectClass, a.Str("effect", "SFXGameEffect_PowerCombo_Biotic"));
        Emit(p, out);
    } else if (name == "modrequest" || name == "modresult") {
        // v0.18.5 (S2): squad menu weapon mods
        const long group = a.Int("group", -1);
        if (group < 0 || group >= kLoadoutGroups) { error = "group=0..5 required"; return false; }
        const std::string weapon = a.Str("weapon", "");
        if (weapon.empty()) { error = "weapon=<loadout name> required"; return false; }
        if (name == "modrequest") {
            WeaponModRequestPacket p{};
            p.group = static_cast<uint8_t>(group);
            CopyToField(p.weapon, weapon);
            CopyToField(p.mod[0], a.Str("mod1", ""));
            CopyToField(p.mod[1], a.Str("mod2", ""));
            Emit(p, out);
        } else {
            WeaponModResultPacket p{};
            p.result = a.Int("ok", 1) ? kMenuResultOk : kMenuResultRefused;
            if (!SquadFromName(a.Str("squad", "garrus"), p.squadmate)) { error = "squad=<name>"; return false; }
            p.group = static_cast<uint8_t>(group);
            CopyToField(p.weapon, weapon);
            CopyToField(p.mod[0], a.Str("mod1", ""));
            CopyToField(p.mod[1], a.Str("mod2", ""));
            CopyToField(p.reason, a.Str("reason", ""));
            Emit(p, out);
        }
    } else if (name == "outfitrequest") {
        OutfitRequestPacket p{};
        p.appearanceId = static_cast<int32_t>(a.Int("id", 0));
        Emit(p, out);
    } else if (name == "outfitresult") {
        OutfitResultPacket p{};
        p.result = a.Int("ok", 1) ? kMenuResultOk : kMenuResultRefused;
        if (!SquadFromName(a.Str("squad", "garrus"), p.squadmate)) { error = "squad=<name>"; return false; }
        p.appearanceId = static_cast<int32_t>(a.Int("id", 0));
        CopyToField(p.reason, a.Str("reason", ""));
        Emit(p, out);
    } else if (name == "powercastfx") {
        // v0.18.4 D1: a host cast to play on our copy of the caster (host -> sim client). caster: 0 Shepard, 1-8 squadmate.
        PowerCastFxPacket p{};
        const long caster = a.Int("caster", 0);
        if (caster < 0 || caster > 9) { error = "caster=0..9"; return false; }
        p.caster = static_cast<uint8_t>(caster);
        const long cmd = a.Int("cmd", kCastFxStart);   // v0.18.6: 2 buff on, 3 buff off
        if (cmd < 0 || cmd > kCastFxBuffOff) { error = "cmd=0 start|1 interrupt|2 buff on|3 buff off"; return false; }
        p.cmd = static_cast<uint8_t>(cmd);
        p.powerID = static_cast<uint8_t>(a.Int("id", 0));
        p.flags = static_cast<uint8_t>((a.Int("proj", 0) ? kCastFxProjectile : 0) | (a.Int("grenade", 0) ? kCastFxGrenade : 0) |
                                       (a.Int("detonate", 0) ? kCastFxDetonate : 0));   // v0.18.10 B1
        p.targetNetID = static_cast<uint32_t>(std::strtoul(a.Str("target", "0").c_str(), nullptr, 10));
        p.aimX = a.Float("x", out.selfPos[0] + 800.0f); p.aimY = a.Float("y", out.selfPos[1]); p.aimZ = a.Float("z", out.selfPos[2]);
        const std::string power = a.Str("power", "");
        if (power.empty()) { error = "power=<name> required"; return false; }
        CopyToField(p.powerName, power);
        Emit(p, out);
    } else if (name == "pickup" || name == "pickuptaken") {
        // v0.8.0 item 26: kind 1 treasure, 2 dropped weapon; hash= from the `loot` probe, x/y/z for spawned ones.
        const long kind = a.Int("kind", PickupKind::Treasure);
        if (kind < 1 || kind > PickupKind::Node) { error = "kind=1|2|3|4|5"; return false; }   // v0.18.1: 4 armor; v0.18.4: 5 node
        const uint32_t hash = static_cast<uint32_t>(std::strtoul(a.Str("hash", "0").c_str(), nullptr, 10));
        if (name == "pickup") {
            PickupRequestPacket p{};
            p.kind = static_cast<uint8_t>(kind);
            p.pathHash = hash;
            p.x = a.Float("x", 0.0f); p.y = a.Float("y", 0.0f); p.z = a.Float("z", 0.0f);
            Emit(p, out);
        } else {
            PickupTakenPacket p{};
            p.kind = static_cast<uint8_t>(kind);
            p.byPlayer = static_cast<uint8_t>(a.Int("by", 0));
            p.pathHash = hash;
            p.x = a.Float("x", 0.0f); p.y = a.Float("y", 0.0f); p.z = a.Float("z", 0.0f);
            Emit(p, out);
        }
    } else if (name == "pickupstore") {
        // v0.18.4 (S5): host -> sim client. guid=A,B,C,D (a used node) or var=<name> value=<n> (a player variable).
        PickupStorePacket p{};
        p.byPlayer = static_cast<uint8_t>(a.Int("by", 0));
        const std::string var = a.Str("var", "");
        if (!var.empty()) {
            p.kind = PickupStoreKind::PlayerVariable;
            CopyToField(p.name, var);
            p.value = static_cast<int32_t>(a.Int("value", 1));
        } else {
            const std::string g = a.Str("guid", "");
            p.kind = PickupStoreKind::UsedGuid;
            if (std::sscanf(g.c_str(), "%d,%d,%d,%d", &p.guid[0], &p.guid[1], &p.guid[2], &p.guid[3]) != 4) {
                error = "guid=A,B,C,D or var=<name> value=<n>";
                return false;
            }
        }
        Emit(p, out);
    } else if (name == "enemyreact") {
        // v0.18.6 (T7.5): host -> sim client.
        EnemyReactionPacket p{};
        p.netID = static_cast<uint32_t>(std::strtoul(a.Str("id", "0").c_str(), nullptr, 10));
        const long action = a.Int("action", -1);
        if (!p.netID || action < 1 || action > 255) { error = "id=<net id> action=1..255"; return false; }
        p.action = static_cast<uint8_t>(action);
        Emit(p, out);
    } else if (name == "hostsaved") {
        // v0.18.6 (T1.1/T1.4): the host loaded / saved a save (host -> sim client); size and crc 0 = "no copy here"
        HostSaveChangedPacket p{};
        const long kind = a.Int("kind", SaveChangeKind::Loaded);
        if (kind != SaveChangeKind::Loaded && kind != SaveChangeKind::Saved) { error = "kind=1 (loaded) or 2 (saved)"; return false; }
        p.kind = static_cast<uint8_t>(kind);
        const std::string career = a.Str("career", ""), file = a.Str("file", "");
        if (career.empty() || file.empty()) { error = "career=<folder> file=<name>.pcsav required"; return false; }
        CopyToField(p.careerFolder, career);
        CopyToField(p.saveFileName, file);
        p.sizeBytes = static_cast<uint32_t>(a.Int("size", 0));
        p.crc32 = static_cast<uint32_t>(std::strtoul(a.Str("crc", "0").c_str(), nullptr, 10));
        Emit(p, out);
    } else if (name == "regenrules") {
        // v0.18.6 (D-b): the host's regen settings for players' squadmates (host -> sim client).
        SquadRegenRulesPacket p{};
        const long delay = a.Int("delay", 12), refill = a.Int("refill", 10);
        if (delay < 0 || delay > 60 || refill < 0 || refill > 60) { error = "delay=0..60 refill=0..60"; return false; }
        p.delaySec = static_cast<uint8_t>(delay);
        p.refillSec = static_cast<uint8_t>(refill);
        Emit(p, out);
    } else if (name == "hitflash") {
        // v0.18.10 (B6): a hit on our squadmate with a flashing damage type (host -> sim client).
        HitFlashPacket p{};
        if (!a.Has("squad") || !SquadFromName(a.Str("squad"), p.squadmate) || p.squadmate == SquadmateID::None) { error = "squad=<name> required"; return false; }
        CopyToField(p.damageType, a.Str("type", "SFXDamageType_Explosion"));
        Emit(p, out);
    } else if (name == "learnpower") {
        // v0.18.10 (B4/S6): learn or remove an extra power for our squadmate (client -> sim host).
        LearnPowerRequestPacket p{};
        const long action = a.Int("action", kLearnPower);
        if (action < kLearnPower || action > kLearnRemoveAll) { error = "action=0 learn|1 remove|2 remove all"; return false; }
        p.action = static_cast<uint8_t>(action);
        const std::string power = a.Str("power", "");
        if (power.empty() && action != kLearnRemoveAll) { error = "power=<class path or name> required"; return false; }
        CopyToField(p.powerClass, power);
        Emit(p, out);
    } else if (name == "learnresult") {
        // v0.18.10 (B4/S6): the host's answer or its rules (action=3) (host -> sim client); v0.18.13 (J5): action=4 a sync
        LearnPowerResultPacket p{};
        const long action = a.Int("action", kLearnPower);
        if (action < kLearnPower || action > kLearnSyncEnd) { error = "action=0..5"; return false; }   // v0.18.16: 5 = kLearnSyncEnd
        p.action = static_cast<uint8_t>(action);
        if (!a.Has("squad") || !SquadFromName(a.Str("squad"), p.squadmate)) { error = "squad=<name> required"; return false; }
        p.ok = a.Int("ok", 1) ? 1 : 0;
        p.allowed = a.Int("allowed", 1) ? 1 : 0;
        const long mx = a.Int("max", 2), pts = a.Int("points", -1);
        if (mx < 0 || mx > 3 || pts < -1 || pts > 999) { error = "max=0..3 points=-1..999"; return false; }
        p.maxExtra = static_cast<uint8_t>(mx);
        p.points = static_cast<int16_t>(pts);
        CopyToField(p.powerClass, a.Str("power", ""));
        CopyToField(p.reason, a.Str("reason", ""));
        Emit(p, out);
    } else if (name == "streamstates") {
        // v0.18.34 (H1): the host's world streaming state names (host -> sim client): names=A,B on=A map=<persistent map>
        WorldStreamStatesPacket p{};
        CopyToField(p.mapName, a.Str("map", ""));
        const std::string list = a.Str("names", ""), on = "," + a.Str("on", "") + ",";
        size_t start = 0;
        while (start < list.size() && p.count < kMaxWorldStreamStates) {
            size_t end = list.find(',', start);
            if (end == std::string::npos) end = list.size();
            const std::string n = list.substr(start, end - start);
            if (!n.empty()) {
                if (n.size() >= kWorldStreamStateName) { error = "a state name is too long"; return false; }
                CopyToField(p.names[p.count], n);
                if (on.find("," + n + ",") != std::string::npos) p.enabledBits |= 1u << p.count;
                ++p.count;
            }
            start = end + 1;
        }
        if (p.count == 0) { error = "names=<state>[,<state>...] required (on=<state>,... map=<map>)"; return false; }
        Emit(p, out);
    } else if (name == "bodyanim") {
        // v0.18.68 (X2): a co-op player's walk body animation (client -> host, or host -> sim client with slot=<n>):
        // seq=<sequence> set=<anim set> time=<s> rate=<r> playing=0|1
        BodyAnimPacket p{};
        const int64_t pl = a.Int("playing", 1), slot = a.Int("slot", 1);
        if (pl < 0 || pl > 1 || slot < 0 || slot > 3) { error = "playing=0|1 slot=0..3"; return false; }
        p.playing = static_cast<uint8_t>(pl);
        p.playerIndex = static_cast<uint8_t>(slot);
        p.time = a.Float("time", 0.0f);
        p.rate = a.Float("rate", 1.0f);
        const std::string seq = a.Str("seq", ""), set = a.Str("set", "");
        if (seq.size() >= kBodyAnimName || set.size() >= kBodyAnimName) { error = "seq/set names are too long"; return false; }
        if (p.playing && seq.empty()) { error = "seq=<sequence> required (set=<anim set> time=<s> rate=<r> playing=0|1 slot=<n>)"; return false; }
        CopyToField(p.seqName, seq);
        CopyToField(p.setName, set);
        Emit(p, out);
    } else if (name == "helm") {
        // ME3 458, ME1/ME2 508: the galaxy map's helm. op=request|release (client -> host) or op=state slot=<pilot, 255 nobody>
        // refused=0|1 (host -> sim client)
        HelmPacket p{};
        const std::string op = a.Str("op", "");
        if (op == "request") p.op = HelmOp::Request;
        else if (op == "release") p.op = HelmOp::Release;
        else if (op == "state") p.op = HelmOp::State;
        else { error = "op=request|release|state required (state: slot=<0-3, 255 nobody> refused=0|1)"; return false; }
        const int64_t slot = a.Int("slot", 255), refused = a.Int("refused", 0);
        if ((slot < 0 || slot > 3) && slot != 255) { error = "slot=0..3 or 255 (nobody)"; return false; }
        if (refused < 0 || refused > 1) { error = "refused=0|1"; return false; }
        p.pilotSlot = static_cast<uint8_t>(slot);
        p.flags = refused ? kHelmRefused : 0;
        Emit(p, out);
    } else if (name == "galaxyaction") {
        // ME3 458, ME1/ME2 508: op=travel|survey|land|resource|buy|other a= b= c= path=<object path> id=<request id> (client -> host)
        GalaxyActionPacket p{};
        const std::string op = a.Str("op", "");
        if (op == "travel") p.op = GalaxyActionOp::Travel;
        else if (op == "survey") p.op = GalaxyActionOp::Survey;
        else if (op == "land") p.op = GalaxyActionOp::Land;
        else if (op == "resource") p.op = GalaxyActionOp::Resource;
        else if (op == "buy") p.op = GalaxyActionOp::Buy;
        else if (op == "other") p.op = GalaxyActionOp::Other;
        else if (op == "probehit") p.op = GalaxyActionOp::ProbeHit;   // ME2 510
        else if (op == "deplete") p.op = GalaxyActionOp::Deplete;
        else { error = "op=travel|survey|land|resource|buy|other required (a= b= c= path= id=)"; return false; }
        const int64_t id = a.Int("id", 1);
        if (id < 0 || id > 255) { error = "id=0..255"; return false; }
        p.requestId = static_cast<uint8_t>(id);
        p.a = static_cast<int32_t>(a.Int("a", 0));
        p.b = static_cast<int32_t>(a.Int("b", 0));
        p.c = static_cast<int32_t>(a.Int("c", 0));
        const std::string path = a.Str("path", "");
        CopyToField(p.path, path);
        if (!path.empty()) {
            // v0.21.41 (me1-qa: ME1's SendAction and HostAction hash only the part before a "|Name"): so does the builder
            std::string lower = path.substr(0, path.find('|'));
            for (char& ch : lower) ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
            p.pathHash = Fnv1a32(lower.c_str());
        }
        Emit(p, out);
    } else if (name == "galaxyresult") {
        // op=<as galaxyaction> result=ok|declined|busy|failed a= id= (host -> sim client)
        GalaxyActionResultPacket p{};
        const std::string op = a.Str("op", "other"), res = a.Str("result", "ok");
        if (op == "travel") p.op = GalaxyActionOp::Travel;
        else if (op == "survey") p.op = GalaxyActionOp::Survey;
        else if (op == "land") p.op = GalaxyActionOp::Land;
        else if (op == "resource") p.op = GalaxyActionOp::Resource;
        else if (op == "buy") p.op = GalaxyActionOp::Buy;
        else if (op == "other") p.op = GalaxyActionOp::Other;
        else if (op == "probehit") p.op = GalaxyActionOp::ProbeHit;   // ME2 510
        else if (op == "deplete") p.op = GalaxyActionOp::Deplete;
        else { error = "op=travel|survey|land|resource|buy|other"; return false; }
        if (res == "ok") p.result = GalaxyActionCode::Ok;
        else if (res == "declined") p.result = GalaxyActionCode::Declined;
        else if (res == "busy") p.result = GalaxyActionCode::Busy;
        else if (res == "failed") p.result = GalaxyActionCode::Failed;
        else { error = "result=ok|declined|busy|failed"; return false; }
        const int64_t id = a.Int("id", 1);
        if (id < 0 || id > 255) { error = "id=0..255"; return false; }
        p.requestId = static_cast<uint8_t>(id);
        p.a = static_cast<int32_t>(a.Int("a", 0));
        Emit(p, out);
    } else if (name == "ownvehicle") {
        // health= max= destroyed=0|1 serial= (host -> sim client; ME2 512)
        OwnVehicleStatePacket p{};
        p.health = static_cast<int32_t>(a.Int("health", 100));
        p.healthMax = static_cast<int32_t>(a.Int("max", 100));
        const int64_t serial = a.Int("serial", 1);
        if (serial < 0 || serial > 255) { error = "serial=0..255"; return false; }
        p.serial = static_cast<uint8_t>(serial);
        if (a.Int("destroyed", 0)) p.flags |= kOwnVehicleDestroyed;
        Emit(p, out);
    } else if (name == "missionfailed") {
        // failed=0|1 serial= (host -> sim client; ME2 519)
        HostMissionFailedPacket p{};
        p.failed = a.Int("failed", 1) ? 1 : 0;
        const int64_t serial = a.Int("serial", 1);
        if (serial < 0 || serial > 65535) { error = "serial=0..65535"; return false; }
        p.serial = static_cast<uint16_t>(serial);
        Emit(p, out);
    } else if (name == "opseek") {
        // path=<matinee full path> pos=<seconds> rate=<play rate> (host -> sim client; ME1 521)
        KismetOpSeekPacket p{};
        const std::string path = a.Str("path", "");
        if (path.empty()) { error = "path=<matinee full path>"; return false; }
        p.opPathHash = Fnv1a32(path.c_str());
        p.position = static_cast<float>(a.Int("pos", 0));
        p.playRate = static_cast<float>(a.Int("rate", 1));
        if (p.position < 0.0f || p.position > 3600.0f) { error = "pos=0..3600"; return false; }
        Emit(p, out);
    } else if (name == "shepardlook") {
        // armor=<item key, e.g. i12.m3.l5> helmet=0|1 crew=0|1 (host -> sim client; ME1 511, crew 523)
        ShepardLookPacket p{};
        CopyToField(p.armor, a.Str("armor", ""));
        if (a.Int("helmet", 0)) p.flags |= kShepLookHelmet;
        if (a.Int("crew", 0)) p.flags |= kShepLookCrew;
        Emit(p, out);
    } else if (name == "enemycast") {
        // v0.21.144 (G3): caster=<census id> target=<census id, 0 none> power=<PowerName> x= y= z= (host -> sim client; ME1/ME2 516)
        EnemyCastFxPacket p{};
        p.casterNetID = static_cast<uint32_t>(a.Int("caster", 0));
        p.targetNetID = static_cast<uint32_t>(a.Int("target", 0));
        p.aimX = a.Float("x", 0.0f); p.aimY = a.Float("y", 0.0f); p.aimZ = a.Float("z", 0.0f);
        CopyToField(p.powerName, a.Str("power", ""));
        Emit(p, out);
    } else if (name == "galaxynotice") {
        // v0.21.143 (H3): strref=<id> slot=<player> text=<host's text> (host -> sim client; ME1/ME2 515)
        GalaxyNoticePacket p{};
        p.strRef = static_cast<int32_t>(a.Int("strref", 0));
        const int64_t slot = a.Int("slot", 0);
        if (slot < 0 || slot > 255) { error = "slot=0..255"; return false; }
        p.slot = static_cast<uint8_t>(slot);
        CopyToField(p.text, a.Str("text", ""));
        Emit(p, out);
    } else if (name == "grenade") {
        // ME1 524: op=state|blast|count|refused|arm (host -> sim client) or op=throw (client -> host). id= slot= stuck= left= x= y= z= vx= vy= vz=
        GrenadePacket p{};
        const std::string op = a.Str("op", "");
        if (op == "state") p.op = GrenadeOp::State;
        else if (op == "blast") p.op = GrenadeOp::Blast;
        else if (op == "count") p.op = GrenadeOp::Count;
        else if (op == "refused") p.op = GrenadeOp::Refused;
        else if (op == "throw") p.op = GrenadeOp::Throw;
        else if (op == "arm") p.op = GrenadeOp::Arm;
        else { error = "op=state|blast|count|refused|throw|arm required (id= slot= stuck= left= x= y= z= vx= vy= vz=)"; return false; }
        const int64_t id = a.Int("id", 1), slot = a.Int("slot", 0), stuck = a.Int("stuck", 0), left = a.Int("left", -1);
        if (id < 0 || id > 255 || slot < 0 || slot > 3 || stuck < 0 || stuck > 1 || left < -1 || left > 100) { error = "id=0..255 slot=0..3 stuck=0|1 left=-1..100"; return false; }
        p.id = static_cast<uint8_t>(id);
        p.slot = static_cast<uint8_t>(slot);
        p.stuck = static_cast<uint8_t>(stuck);
        p.left = static_cast<int8_t>(left);
        p.pos[0] = a.Float("x", 0.0f); p.pos[1] = a.Float("y", 0.0f); p.pos[2] = a.Float("z", 0.0f);
        p.vel[0] = a.Float("vx", 0.0f); p.vel[1] = a.Float("vy", 0.0f); p.vel[2] = a.Float("vz", 0.0f);
        Emit(p, out);
    } else if (name == "makogunner") {
        // v0.20.113 (ME1 D2): the Mako gunner seat. op=aim|take|leave (client -> host) or op=state slot=<gunner, 255 none>
        // paused=0|1 (host -> sim client); aim: x= y= z= fire=<1 gun, 2 cannon> target=<census id> seq=<n>
        MakoGunnerPacket p{};
        const std::string op = a.Str("op", "");
        if (op == "aim") p.op = MakoGunnerOp::Aim;
        else if (op == "take") p.op = MakoGunnerOp::Take;
        else if (op == "leave") p.op = MakoGunnerOp::Leave;
        else if (op == "state") p.op = MakoGunnerOp::State;
        else if (op == "onfoot") p.op = MakoGunnerOp::OnFoot;   // v0.21.41 (ME1 G6)
        else if (op == "board") p.op = MakoGunnerOp::Board;
        else { error = "op=aim|take|leave|state|onfoot|board required (aim: x= y= z= fire= target= seq=; state: slot= paused=)"; return false; }
        const int64_t slot = a.Int("slot", 255), fire = a.Int("fire", 0), paused = a.Int("paused", 0), seq = a.Int("seq", 1);
        if ((slot < 0 || slot > 3) && slot != 255) { error = "slot=0..3 or 255 (nobody)"; return false; }
        if (fire < 0 || fire > 3 || paused < 0 || paused > 1 || seq < 0 || seq > 0xFFFFFFFFLL) { error = "fire=0..3 paused=0|1 seq=<n>"; return false; }
        p.gunnerSlot = static_cast<uint8_t>(slot);
        p.fire = static_cast<uint8_t>(p.op == MakoGunnerOp::State ? (paused ? kMakoSeatPaused : 0) : fire);
        p.sequence = static_cast<uint32_t>(seq);
        p.targetNetId = static_cast<uint32_t>(a.Int("target", 0));
        p.aim[0] = a.Float("x", 0.0f);
        p.aim[1] = a.Float("y", 0.0f);
        p.aim[2] = a.Float("z", 0.0f);
        Emit(p, out);
    } else if (name == "opresult") {
        // v0.18.92 (census worklist C2): host -> sim client: the outputs a host check / random pick fired. path=<op path> mask=<bits>
        KismetOpResultPacket p{};
        const std::string path = a.Str("path", "");
        const int64_t mask = a.Int("mask", 1);
        if (path.empty() || path.size() >= static_cast<size_t>(kMaxKismetPath)) { error = "path=<op full path> required (mask=<output bits>)"; return false; }
        if (mask <= 0 || mask > 0xFFFFFFFFLL) { error = "mask=<output bits>, not 0"; return false; }
        CopyToField(p.path, path);
        p.pathHash = Fnv1a32(p.path);
        p.outputMask = static_cast<uint32_t>(mask);
        Emit(p, out);
    } else if (name == "opnet") {
        // v0.18.94 (census #4): an op-net digest (host -> sim client, or client -> host): map=<persistent map> seq=<world number>
        // start=0|1 ops=<hash>:<runs>[:<skipped>],... (hash in hex, as the OpNet lines print it)
        OpNetDigestHeader h{};
        const std::string map = a.Str("map", "");
        if (map.empty()) { error = "map=<persistent map> required (seq=<n> start=0|1 ops=<hexhash>:<runs>[:<skipped>],...)"; return false; }
        std::string low = map;
        for (auto& c : low) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        h.mapHash = Fnv1a32(low.c_str());
        h.worldSeq = static_cast<uint32_t>(a.Int("seq", 1));
        h.flags = a.Int("start", 0) ? kOpNetWorldStart : 0;
        std::vector<OpNetEntry> entries;
        const std::string ops = a.Str("ops", "");
        size_t pos = 0;
        while (pos < ops.size()) {
            size_t comma = ops.find(',', pos);
            if (comma == std::string::npos) comma = ops.size();
            const std::string item = ops.substr(pos, comma - pos);
            pos = comma + 1;
            if (item.empty()) continue;
            OpNetEntry e{};
            unsigned long hash = 0, runs = 0, skipped = 0;
            const int n = sscanf(item.c_str(), "%lx:%lu:%lu", &hash, &runs, &skipped);
            if (n < 2 || runs > 65535 || skipped > runs) { error = "ops entry '" + item + "': <hexhash>:<runs>[:<skipped>]"; return false; }
            e.pathHash = static_cast<uint32_t>(hash);
            e.runs = static_cast<uint16_t>(runs);
            e.skipped = static_cast<uint16_t>(skipped);
            entries.push_back(e);
        }
        if (entries.size() > static_cast<size_t>(kOpNetMaxEntries)) { error = "at most 64 ops"; return false; }
        if (entries.empty() && !h.flags) { error = "ops=... required unless start=1"; return false; }
        h.count = static_cast<uint8_t>(entries.size());
        out.bytes.resize(sizeof(h) + entries.size() * sizeof(OpNetEntry));
        memcpy(out.bytes.data(), &h, sizeof(h));
        if (!entries.empty()) memcpy(out.bytes.data() + sizeof(h), entries.data(), entries.size() * sizeof(OpNetEntry));
    } else if (name == "statenet") {
        // v0.21.23 (automation item 1): a state-net digest (host -> sim client, or client -> host): map=<persistent map> seq=<world number>
        // start=0|1 vals=<name>/<field>/<a>[/<b>[/<c>]],... (name hashed lower case as StateNet does; field = the StateNet::Field number)
        StateNetDigestHeader h{};
        const std::string map = a.Str("map", "");
        if (map.empty()) { error = "map=<persistent map> required (seq=<n> start=0|1 vals=<name>/<field>/<a>[/<b>[/<c>]],...)"; return false; }
        std::string low = map;
        for (auto& c : low) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
        h.mapHash = Fnv1a32(low.c_str());
        h.worldSeq = static_cast<uint32_t>(a.Int("seq", 1));
        h.flags = a.Int("start", 0) ? kStateNetWorldStart : 0;
        std::vector<StateNetEntry> entries;
        const std::string vals = a.Str("vals", "");
        size_t pos = 0;
        while (pos < vals.size()) {
            size_t comma = vals.find(',', pos);
            if (comma == std::string::npos) comma = vals.size();
            const std::string item = vals.substr(pos, comma - pos);
            pos = comma + 1;
            if (item.empty()) continue;
            const size_t slash = item.find('/');
            if (slash == std::string::npos || slash == 0) { error = "vals entry '" + item + "': <name>/<field>/<a>[/<b>[/<c>]]"; return false; }
            std::string nm = item.substr(0, slash);
            for (auto& c : nm) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
            int field = 0;
            long v0 = 0, v1 = 0, v2 = 0;
            const int n = sscanf(item.c_str() + slash + 1, "%d/%ld/%ld/%ld", &field, &v0, &v1, &v2);
            if (n < 2 || field < 1 || field > 255) { error = "vals entry '" + item + "': <name>/<field>/<a>[/<b>[/<c>]]"; return false; }
            StateNetEntry e{};
            e.key = Fnv1a32(nm.c_str());
            e.field = static_cast<uint8_t>(field);
            e.v[0] = static_cast<int32_t>(v0);
            e.v[1] = static_cast<int32_t>(v1);
            e.v[2] = static_cast<int32_t>(v2);
            entries.push_back(e);
        }
        if (entries.size() > static_cast<size_t>(kStateNetMaxEntries)) { error = "at most 48 values"; return false; }
        if (entries.empty() && !h.flags) { error = "vals=... required unless start=1"; return false; }
        h.count = static_cast<uint8_t>(entries.size());
        out.bytes.resize(sizeof(h) + entries.size() * sizeof(StateNetEntry));
        memcpy(out.bytes.data(), &h, sizeof(h));
        if (!entries.empty()) memcpy(out.bytes.data() + sizeof(h), entries.data(), entries.size() * sizeof(StateNetEntry));
    } else if (name == "hostmenu") {
        // v0.18.6 (T2): host -> sim client.
        HostMenuStatePacket p{};
        const int64_t w = a.Int("where", 1);
        if (w < 0 || w > 3) { error = "where=0 (in a game), 1 (main menu), 2 (character creation) or 3 (can't save here, v0.18.17)"; return false; }
        p.where = static_cast<uint8_t>(w);
        Emit(p, out);
    } else if (name == "logreq") {
        Emit(LogRequestPacket{}, out);
    } else if (name == "savereq") {
        Emit(SaveStateRequestPacket{}, out);
    } else if (name == "hex") {
        if (!ParseHex(a.Str("data"), out.bytes)) { error = "data=<even number of hex digits> required"; return false; }
    } else {
        error = name.empty() ? "no packet name" : "unknown packet '" + name + "'";
        return false;
    }
    return true;
}

} // namespace ME3Coop
