#pragma once
// The dialogue vote's rule once its time is up, the same in all three games (user decision 27 Dec 2026: the box stays open for a player
// who hasn't answered, so the host isn't forced to pick).

#include <string>
#include <vector>

namespace ME3Coop {

enum class Voter : unsigned char {
    None,        // no player in this slot, or not connected (its old vote doesn't count)
    Away,        // connected, but not known to be in the host's scene (loading, elsewhere): never holds up a winner
    Here,        // in the host's scene: the vote waits for its answer
};

struct VoteTally {
    enum class Next { Pick, StayOpen, HostDecides };
    Next next = Next::HostDecides;
    int best = -1;        // Pick: the reply
    int bestCount = 0;    // the most votes a reply has
    int voters = 0;       // players who voted
    int missing = 0;      // connected players who haven't
};

// Once the vote's time is up and someone has voted, the others get this long (user decision 27 Dec 2026)
constexpr double kVoteGraceMs = 10000.0;

// votes[slot]: a reply 0..replies-1, anything else is no vote. Slot 0 (the host) never votes. graceOver: kVoteGraceMs have passed since
// the later of the time being up and the first vote.
inline VoteTally TallyVotes(const int* votes, const Voter* who, int slots, int replies, bool graceOver) {
    VoteTally r;
    bool tie = false, waitHere = false;
    for (int s = 1; s < slots; ++s) {
        if (who[s] == Voter::None) continue;
        if (votes[s] >= 0 && votes[s] < replies) { ++r.voters; continue; }
        ++r.missing;
        if (who[s] == Voter::Here) waitHere = true;
    }
    for (int i = 0; i < replies; ++i) {
        int n = 0;
        for (int s = 1; s < slots; ++s) if (who[s] != Voter::None && votes[s] == i) ++n;
        if (n > r.bestCount) { r.best = i; r.bestCount = n; tie = false; }
        else if (n == r.bestCount && n > 0) tie = true;
    }
    const bool winner = r.best >= 0 && !tie;
    if (!winner) r.best = -1;
    const bool lastCall = graceOver && r.voters > 0;   // with no votes there is nothing to decide: the box stays open
    r.next = waitHere && !lastCall ? VoteTally::Next::StayOpen
           : winner ? VoteTally::Next::Pick
           : r.missing > 0 && !lastCall ? VoteTally::Next::StayOpen : VoteTally::Next::HostDecides;
    return r;
}

// The host's line while the box is open and nobody has voted (user decision 27 Dec 2026); "" with no names.
inline std::string VoteWaitingLine(const std::vector<std::string>& names) {
    if (names.empty()) return std::string();
    std::string who = names[0];
    for (size_t i = 1; i < names.size(); ++i) who += (i + 1 == names.size() ? " and " : ", ") + names[i];
    return "Waiting for " + who + " to vote (you can pick any time)";
}

} // namespace ME3Coop
