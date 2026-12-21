#pragma once
#include "engine_observer.h"
#include "sentinel_commands.h"

namespace sentinel::ap_controls {
struct KeyLatch {
    bool latched = true;
    uint64_t released_at = 0;
    int key = -1;

    bool press(int vk, bool down, uint64_t now, bool allowed) {
        if (!allowed || !vk || key != vk) {
            key = vk;
            latched = true;
            released_at = 0;
            return false;
        }
        if (down) {
            const bool edge = !latched;
            released_at = 0;
            latched = true;
            return edge;
        }
        if (!released_at) released_at = now;
        if (now - released_at >= 120) latched = false;
        return false;
    }
};
void set_refill_key(int vk);
bool refill_request(KeyLatch&, int vk, bool down, uint64_t now, bool allowed, sc_command_request&);
void poll_refill(uintptr_t player, uint64_t stamp);
bool install(const engine::Binding&, HANDLE stop);
void stop();
bool input_inhibited() noexcept;
bool recovery_input_allowed() noexcept;
}
