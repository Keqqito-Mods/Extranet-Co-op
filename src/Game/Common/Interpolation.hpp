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

namespace ME3Coop {

constexpr double kInterpDelayMs = 100.0;
constexpr double kMaxExtrapolateMs = 200.0;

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

class InterpolationBuffer {
public:
    static constexpr int kCapacity = 32;

    void Reset() { m_count = 0; m_head = 0; m_hasOffset = false; m_lastSeq = 0; m_hasSeq = false; }
    bool Empty() const { return m_count == 0; }

    // Returns false if the sample is older than one we already have.
    bool Push(const TransformSample& s, double localNowMs) {
        if (m_hasSeq && static_cast<int32_t>(s.sequence - m_lastSeq) <= 0) return false;
        m_lastSeq = s.sequence;
        m_hasSeq = true;

        const double diff = localNowMs - static_cast<double>(s.senderTimeMs);
        if (!m_hasOffset) { m_offset = diff; m_hasOffset = true; }
        else if (diff < m_offset) m_offset = diff;                  // packet arrived "faster": tighten
        else m_offset += (diff - m_offset) * 0.02;                  // slow drift / clock skew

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
        const double target = localNowMs - m_offset - kInterpDelayMs;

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

    const TransformSample* Newest() const { return m_count ? &At(m_count - 1).sample : nullptr; }

private:
    struct Entry { TransformSample sample; double senderTime = 0; };
    const Entry& At(int i) const { return m_entries[(m_head + i) % kCapacity]; }

    Entry m_entries[kCapacity];
    int m_head = 0;
    int m_count = 0;
    double m_offset = 0;
    bool m_hasOffset = false;
    uint32_t m_lastSeq = 0;
    bool m_hasSeq = false;
};

} // namespace ME3Coop
