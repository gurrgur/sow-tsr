#pragma once
#include <cstdint>

namespace tsr_toggle {

constexpr std::uint64_t kHoldMs = 800;
constexpr int kPadSlots = 4;
constexpr std::uint16_t kButtonL3 = 0x0040, kButtonR3 = 0x0080;

struct PadSample
{
    int apiIndex = -1;

    // DLLs can expose the same slot. Prefer a complete gesture; never OR
    // together partial button masks from two different input providers.
    void Observe(int api, std::uint16_t buttons)
    {
        constexpr auto sticks = kButtonL3 | kButtonR3;
        if (apiIndex < 0 && (buttons & sticks) == sticks) apiIndex = api;
    }
};

struct ToggleAction
{
    bool toggle = false;
    int padSlot = -1;
    int padApi = -1;
};

class ToggleGesture
{
    bool latched = false;
    int slot = -1;
    std::uint64_t start = 0;

public:
    ToggleAction Update(std::uint64_t now, bool keyDown, const PadSample pads[kPadSlots])
    {
        int active = -1;
        for (int i = 0; i < kPadSlots; ++i)
        {
            if (pads[i].apiIndex < 0) continue;
            if (active < 0 || i == slot) active = i;
        }
        if (active < 0 && !keyDown)
        {
            *this = {};
            return {};
        }
        // F10 and a pad hold count as one press until both are released.
        if (latched) return {};
        if (keyDown)
        {
            latched = true;
            return {true};
        }
        if (active != slot)
        {
            slot = active;
            start = now;
        }
        if (now - start < kHoldMs) return {};
        latched = true;
        return {true, slot, pads[slot].apiIndex};
    }
};

} // namespace tsr_toggle
