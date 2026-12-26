#pragma once
// Snapshot interpolation for remote pawns (players and host-authoritative enemies).
//
// Remote state is rendered kInterpDelayMs behind the newest sample so there are almost
// always two samples to blend between. Packets carry a sequence number (stale ones are
// dropped) and the sender's clock, which keeps the spacing between samples correct even
// when packets arrive in bursts. If we run out of samples we extrapolate along the last
// velocity for a short time, then hold.
//
// Header-only and engine-independent (unit-tested in tests/ProtocolTests.cpp).

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>

namespace ME3Coop {

constexpr double kInterpDelayMs = 100.0;
constexpr double kMaxExtrapolateMs = 200.0;
// C1 step 2 (DECISIONS 26 Dec 2026; me2-qa 004267: 9 % of the frames past the newest message on a clean connection, 20 % at 60 ms with 40
// uneven): a buffer set to follow the connection shows its pawn the messages' gap plus their unevenness behind instead of kInterpDelayMs
constexpr double kMaxFollowDelayMs = 250.0;
constexpr double kFollowSlew = 0.05;          // the delay changes by at most this much of the time that passes: 5 % slower or faster, no jump
constexpr double kFollowIgnoreMs = 300.0;     // a gap or a lateness over this is a hold-up, not the connection's unevenness

struct TransformSample {
    uint32_t sequence = 0;
    uint32_t senderTimeMs = 0;
    float pos[3] = { 0, 0, 0 };
    float vel[3] = { 0, 0, 0 };
    int32_t pitch = 0, yaw = 0, roll = 0;
    int32_t aimPitch = 0, aimYaw = 0;
    uint16_t flags = 0;
};

// Unreal rotators are 16.16: 65536 units per turn. Interpolate along the short arc.
inline int32_t LerpRotUnit(int32_t a, int32_t b, double t) {
    int32_t delta = (b - a) & 0xFFFF;
    if (delta > 32767) delta -= 65536;
    return a + static_cast<int32_t>(std::lround(delta * t));
}

// C1 (DECISIONS 26 Dec 2026), measuring only: what a client shows of the host's moving pawns. One per game, filled by PushMeasured and
// NoteShown; nothing here changes what is shown.
struct InterpMeter {
    static constexpr float kMovingSpeed = 20.0f;      // slower ones hide the fault: not counted
    static constexpr float kTeleportUnits = 1000.0f;  // a jump this big is no guess gone wrong: counted apart
    uint32_t shown = 0, past = 0, held = 0;           // frames of moving pawns; past the newest message; past it by over kMaxExtrapolateMs
    double pastSumMs = 0, pastMaxMs = 0;
    static constexpr double kSilentMs = 500.0;        // further past than this: its messages stopped; counted apart, not in shown or past
    uint32_t silent = 0;
    double delaySumMs = 0;                            // how far behind the shown ones were
    uint32_t arrivals = 0, late = 0;                  // messages; those over 20 ms later than the buffer's clock expected
    double lateSumMs = 0, lateMaxMs = 0;
    uint32_t gaps = 0;                                // sender time between two messages of one pawn
    double gapSumMs = 0, gapMaxMs = 0;
    uint32_t fixes = 0, bigFixes = 0, teleports = 0;  // the shown place moved over 1 / over 10 units by a message's arrival alone
    double fixSum = 0, fixMax = 0;
    uint32_t fixHist[81] = {};                        // jumps over 1 unit, eight steps to a doubling (for the 95th percentile)

    void NoteJump(double jump) {
        if (jump > kTeleportUnits) { ++teleports; return; }
        if (jump <= 1.0) return;
        ++fixes; fixSum += jump;
        if (jump > fixMax) fixMax = jump;
        if (jump > 10.0) ++bigFixes;
        const int i = static_cast<int>(std::log2(jump) * 8.0);
        ++fixHist[i < 0 ? 0 : i > 80 ? 80 : i];
    }
    double Fix95() const {   // the upper edge of the step that holds it, at most the largest jump
        uint32_t left = fixes / 20;
        for (int i = 80; i >= 0; --i) {
            if (fixHist[i] > left) { const double e = std::exp2((i + 1) / 8.0); return e < fixMax ? e : fixMax; }
            left -= fixHist[i];
        }
        return 0;
    }
    std::string Line() const {   // the same words in every game
        const auto per = [](double sum, uint32_t n) { return n ? sum / n : 0.0; };
        char b[640];
        snprintf(b, sizeof b, "%u frames of moving ones, %.1f %% past the newest message (mean %.0f, worst %.0f ms past; %u over the %.0f ms limit); "
                 "%u messages, %.0f ms apart (worst %.0f), late by %.1f ms on average (worst %.0f; %u by over 20); "
                 "jumps as one arrived: %u over 1 unit (mean %.1f, 95th percentile %.1f, worst %.1f), %u over 10, %u teleports; shown %.0f ms behind; %u frames of silent ones left out",
                 shown, 100.0 * per(past, shown), per(pastSumMs, past), pastMaxMs, held, kMaxExtrapolateMs, arrivals, per(gapSumMs, gaps), gapMaxMs,
                 per(lateSumMs, arrivals), lateMaxMs, late, fixes, per(fixSum, fixes), Fix95(), fixMax, bigFixes, teleports, per(delaySumMs, shown), silent);
        return b;
    }
};

class InterpolationBuffer {
public:
    static constexpr int kCapacity = 32;

    void Reset() {
        m_count = 0; m_head = 0; m_hasOffset = false; m_lastSeq = 0; m_hasSeq = false;
        m_lagFrom = m_lagTo = kInterpDelayMs; m_lagAtMs = 0; m_gapMs = 0; m_latePeakMs = 0; m_delayWant = kInterpDelayMs;
    }
    void FollowConnection(bool on) { m_follow = on; }   // off by default: always kInterpDelayMs
    double DelayMs(double localNowMs) const {
        if (!m_follow) return kInterpDelayMs;
        return m_hasOffset ? Lag(localNowMs) - m_offset : kInterpDelayMs;   // as shown now: more for a moment after an early message
    }
    bool Empty() const { return m_count == 0; }

    // Returns false if the sample is older than one we already have.
    bool Push(const TransformSample& s, double localNowMs) {
        if (m_hasSeq && static_cast<int32_t>(s.sequence - m_lastSeq) <= 0) return false;
        m_lastSeq = s.sequence;
        m_hasSeq = true;

        const double diff = localNowMs - static_cast<double>(s.senderTimeMs);
        if (m_follow) Follow(s, diff);
        const bool first = !m_hasOffset;
        const double lagWas = Lag(localNowMs);
        if (!m_hasOffset) { m_offset = diff; m_hasOffset = true; }
        else if (diff < m_offset) m_offset = diff;                  // packet arrived "faster": tighten
        else m_offset += (diff - m_offset) * 0.02;                  // slow drift / clock skew
        // An early message moves m_offset in one step. A following buffer goes there by kFollowSlew, clock and delay together; a big
        // difference (the first message, a hold-up) is set at once
        if (m_follow) {
            m_lagTo = m_offset + m_delayWant;
            m_lagFrom = first || std::fabs(m_lagTo - lagWas) > kFollowIgnoreMs ? m_lagTo : lagWas;
            m_lagAtMs = localNowMs;
        }

        Entry& e = m_entries[(m_head + m_count) % kCapacity];
        if (m_count == kCapacity) m_head = (m_head + 1) % kCapacity; else ++m_count;
        e.sample = s;
        e.senderTime = static_cast<double>(s.senderTimeMs);
        return true;
    }

    // Produces the interpolated state for "now". Returns false if there is no data.
    // snapUnits > 0 (ME1 v0.21.353): two samples further apart than that are a teleport: the earlier one holds until the
    // later one's time, with no places in between. 0 = always blended.
    bool Sample(double localNowMs, TransformSample& out, float snapUnits = 0.0f) const {
        if (m_count == 0) return false;
        const double target = localNowMs - m_offset - DelayMs(localNowMs);

        const Entry& newest = At(m_count - 1);
        if (target >= newest.senderTime) {
            double dt = target - newest.senderTime;
            if (dt > kMaxExtrapolateMs) dt = kMaxExtrapolateMs;
            out = newest.sample;
            for (int i = 0; i < 3; ++i) out.pos[i] += static_cast<float>(newest.sample.vel[i] * dt / 1000.0);
            return true;
        }
        const Entry& oldest = At(0);
        if (target <= oldest.senderTime) { out = oldest.sample; return true; }

        for (int i = m_count - 1; i > 0; --i) {
            const Entry& b = At(i);
            const Entry& a = At(i - 1);
            if (target >= a.senderTime && target <= b.senderTime) {
                if (snapUnits > 0.0f) {
                    double d2 = 0;
                    for (int k = 0; k < 3; ++k) { const double d = static_cast<double>(b.sample.pos[k]) - a.sample.pos[k]; d2 += d * d; }
                    if (d2 > static_cast<double>(snapUnits) * snapUnits) { out = target < b.senderTime ? a.sample : b.sample; return true; }
                }
                const double span = b.senderTime - a.senderTime;
                const double t = span > 0.0 ? (target - a.senderTime) / span : 1.0;
                out = b.sample;
                for (int k = 0; k < 3; ++k) {
                    out.pos[k] = static_cast<float>(a.sample.pos[k] + (b.sample.pos[k] - a.sample.pos[k]) * t);
                    out.vel[k] = static_cast<float>(a.sample.vel[k] + (b.sample.vel[k] - a.sample.vel[k]) * t);
                }
                out.pitch = LerpRotUnit(a.sample.pitch, b.sample.pitch, t);
                out.yaw = LerpRotUnit(a.sample.yaw, b.sample.yaw, t);
                out.roll = LerpRotUnit(a.sample.roll, b.sample.roll, t);
                out.aimPitch = LerpRotUnit(a.sample.aimPitch, b.sample.aimPitch, t);
                out.aimYaw = LerpRotUnit(a.sample.aimYaw, b.sample.aimYaw, t);
                return true;
            }
        }
        out = newest.sample;
        return true;
    }

    // Push, with the jump of the shown place it causes, its lateness and the sender's gap added to `m`
    bool PushMeasured(const TransformSample& s, double localNowMs, InterpMeter& m) {
        TransformSample was, is;
        const bool had = Sample(localNowMs, was);
        const bool clock = m_hasOffset;
        const double lateMs = localNowMs - static_cast<double>(s.senderTimeMs) - m_offset;
        const double gapMs = m_count ? static_cast<double>(s.senderTimeMs) - At(m_count - 1).senderTime : 0.0;
        if (!Push(s, localNowMs)) return false;
        if (!clock || !had) return true;
        ++m.arrivals;
        if (lateMs > 0) { m.lateSumMs += lateMs; if (lateMs > m.lateMaxMs) m.lateMaxMs = lateMs; }
        if (lateMs > 20.0) ++m.late;
        ++m.gaps; m.gapSumMs += gapMs; if (gapMs > m.gapMaxMs) m.gapMaxMs = gapMs;
        if (!Sample(localNowMs, is)) return true;
        double d2 = 0;
        for (int k = 0; k < 3; ++k) { const double d = static_cast<double>(is.pos[k]) - was.pos[k]; d2 += d * d; }
        m.NoteJump(std::sqrt(d2));
        return true;
    }
    // Once for each frame a pawn is shown from this buffer
    void NoteShown(double localNowMs, InterpMeter& m) const {
        if (m_count == 0) return;
        const Entry& n = At(m_count - 1);
        const double v2 = static_cast<double>(n.sample.vel[0]) * n.sample.vel[0] + static_cast<double>(n.sample.vel[1]) * n.sample.vel[1] +
                          static_cast<double>(n.sample.vel[2]) * n.sample.vel[2];
        if (v2 < static_cast<double>(InterpMeter::kMovingSpeed) * InterpMeter::kMovingSpeed) return;
        const double pastMs = localNowMs - m_offset - DelayMs(localNowMs) - n.senderTime;
        if (pastMs > InterpMeter::kSilentMs) { ++m.silent; return; }
        ++m.shown; m.delaySumMs += DelayMs(localNowMs);
        if (pastMs <= 0) return;
        ++m.past; m.pastSumMs += pastMs; if (pastMs > m.pastMaxMs) m.pastMaxMs = pastMs;
        if (pastMs > kMaxExtrapolateMs) ++m.held;
    }

    const TransformSample* Newest() const { return m_count ? &At(m_count - 1).sample : nullptr; }

private:
    // Local time minus the sender's time shown, of a following buffer
    double Lag(double now) const {
        const double most = (now - m_lagAtMs) * kFollowSlew, d = m_lagTo - m_lagFrom;
        return m_lagFrom + (d > most ? most : d < -most ? -most : d);
    }
    void Follow(const TransformSample& s, double diff) {
        if (m_count) {
            const double gap = static_cast<double>(s.senderTimeMs) - At(m_count - 1).senderTime;
            if (gap > 0 && gap < kFollowIgnoreMs) m_gapMs = m_gapMs > 0 ? m_gapMs + (gap - m_gapMs) * 0.1 : gap;
        }
        const double late = m_hasOffset ? diff - m_offset : 0.0;
        m_latePeakMs *= 0.985;                                    // half of it in about 5 s at 10 messages a second
        if (late > m_latePeakMs && late < kFollowIgnoreMs) m_latePeakMs = late;
        const double want = m_gapMs + m_latePeakMs;
        m_delayWant = want < kInterpDelayMs ? kInterpDelayMs : want > kMaxFollowDelayMs ? kMaxFollowDelayMs : want;
    }
    struct Entry { TransformSample sample; double senderTime = 0; };
    const Entry& At(int i) const { return m_entries[(m_head + i) % kCapacity]; }

    Entry m_entries[kCapacity];
    int m_head = 0;
    int m_count = 0;
    double m_offset = 0;
    bool m_hasOffset = false;
    bool m_follow = false;
    double m_delayWant = kInterpDelayMs, m_lagFrom = kInterpDelayMs, m_lagTo = kInterpDelayMs, m_lagAtMs = 0, m_gapMs = 0, m_latePeakMs = 0;
    uint32_t m_lastSeq = 0;
    bool m_hasSeq = false;
};

} // namespace ME3Coop
