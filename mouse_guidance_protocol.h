#pragma once
#include "move_protocol.h"

// Mirrored by the Receiver and usb-proxy-udp. Network byte order.
namespace mouse_guidance {
constexpr size_t packet_size = 64;
constexpr uint64_t lifetime_ns = 30'000'000;
constexpr int max_approach = 25, max_hold = 40, max_idle_step = 2;
constexpr int direction_scale = 10'000, cone_scale = 1000;

struct Advice {
    uint8_t approach = 0, hold = 0;
    int x = 0, y = 0; // Unit direction to the aim point, scaled by direction_scale.
    uint16_t cone_sin = 0;
    int idle_x = 0, idle_y = 0;
};

struct Plan {
    uint64_t session = 0, token = 0, epoch = 0, generation = 0;
    uint64_t engagement = 0, expires_ns = 0; // Zero engagement cancels the current advice.
    uint8_t activation = 0; // Either physical button can activate. Zero means constant tracking.
    Advice advice;
};

inline std::array<uint8_t, packet_size> packet(const Plan& p) {
    using move_protocol::put64;
    std::array<uint8_t, packet_size> bytes{};
    std::memcpy(bytes.data(), "UPG1", 4);
    bytes[4] = 1;
    bytes[5] = p.activation;
    bytes[6] = p.advice.approach;
    bytes[7] = p.advice.hold;
    put64(bytes.data() + 8, p.session);
    put64(bytes.data() + 16, p.token);
    put64(bytes.data() + 24, p.epoch);
    put64(bytes.data() + 32, p.generation);
    put64(bytes.data() + 40, p.engagement);
    put64(bytes.data() + 48, p.expires_ns);
    bytes[56] = uint8_t(uint16_t(p.advice.x) >> 8);
    bytes[57] = uint8_t(p.advice.x);
    bytes[58] = uint8_t(uint16_t(p.advice.y) >> 8);
    bytes[59] = uint8_t(p.advice.y);
    bytes[60] = uint8_t(p.advice.cone_sin >> 8);
    bytes[61] = uint8_t(p.advice.cone_sin);
    bytes[62] = uint8_t(p.advice.idle_x);
    bytes[63] = uint8_t(p.advice.idle_y);
    return bytes;
}

inline bool parse(const uint8_t* p, size_t n, Plan& result) {
    if (n != packet_size || std::memcmp(p, "UPG1", 4) || p[4] != 1)
        return false;
    using move_protocol::u64;
    Plan plan;
    plan.session = u64(p + 8);
    plan.token = u64(p + 16);
    plan.epoch = u64(p + 24);
    plan.generation = u64(p + 32);
    plan.engagement = u64(p + 40);
    plan.expires_ns = u64(p + 48);
    if (!plan.session || !plan.token || !plan.epoch || !plan.generation)
        return false;
    if (!plan.engagement) {
        if (!move_protocol::zero(p + 5, 3) || !move_protocol::zero(p + 48, 16))
            return false;
    } else {
        const auto signed_word = [](const uint8_t* b) {
            const int word = int(b[0]) * 256 + b[1];
            return word < 32768 ? word : word - 65536;
        };
        const auto signed_byte = [](uint8_t b) { return b < 128 ? int(b) : int(b) - 256; };
        plan.activation = p[5];
        auto& a = plan.advice;
        a = {p[6], p[7], signed_word(p + 56), signed_word(p + 58),
             uint16_t(int(p[60]) * 256 + p[61]), signed_byte(p[62]), signed_byte(p[63])};
        if (!plan.expires_ns || plan.engagement > plan.token || a.approach > max_approach ||
            a.hold > max_hold || a.x < -direction_scale || a.x > direction_scale ||
            a.y < -direction_scale || a.y > direction_scale || !a.cone_sin || a.cone_sin > cone_scale ||
            a.idle_x < -max_idle_step || a.idle_x > max_idle_step ||
            a.idle_y < -max_idle_step || a.idle_y > max_idle_step ||
            ((a.idle_x || a.idle_y) && a.idle_x * a.x + a.idle_y * a.y <= 0))
            return false;
    }
    result = plan;
    return true;
}
} // namespace mouse_guidance
