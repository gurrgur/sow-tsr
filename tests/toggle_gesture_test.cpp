#include "../src/toggle_gesture.h"
#include <cassert>

using namespace tsr_toggle;
constexpr auto sticks = kButtonL3 | kButtonR3;
constexpr auto start = 0x0010;
constexpr auto back = 0x0020;

int main()
{
    ToggleGesture gesture;
    auto poll = [&](int ms, int pad0, int pad1 = 0, bool f10 = false) {
        PadSample pads[kPadSlots];
        pads[0].Observe(0, pad0);
        pads[1].Observe(0, pad1);
        return gesture.Update(ms, f10, pads).toggle;
    };
    assert(!poll(0, kButtonL3));
    assert(!poll(500, sticks));
    assert(!poll(1299, sticks));
    assert(poll(1300, sticks));
    assert(!poll(5000, sticks, sticks));
    assert(!poll(6000, 0, sticks));
    assert(!poll(6100, 0));

    // Don't carry elapsed time across pads or disconnects.
    assert(!poll(6200, sticks));
    assert(!poll(6800, 0, sticks));
    assert(!poll(7400, 0, sticks));
    assert(!poll(8000, 0));
    assert(!poll(8100, 0, sticks));
    assert(!poll(8899, 0, sticks));
    assert(poll(8900, 0, sticks));
    assert(!poll(9000, 0));

    // F10 and a completed hold on the same frame are a single toggle.
    assert(!poll(9100, sticks));
    assert(poll(9900, sticks, 0, true));
    assert(!poll(10000, 0, 0, true));
    assert(!poll(11000, sticks));
    assert(!poll(12000, 0));
    assert(poll(12001, 0, 0, true));
    assert(!poll(12002, 0));

    // No menu button, including the former Back+Start combo, toggles TSR.
    assert(!poll(12100, start));
    assert(!poll(13000, start));
    assert(!poll(13100, start | back));
    assert(!poll(14500, start | back));

    PadSample pads[kPadSlots];
    pads[3].Observe(0, kButtonL3);
    pads[3].Observe(1, kButtonR3);
    assert(pads[3].apiIndex == -1);
    pads[3].Observe(1, sticks);
    pads[3].Observe(2, sticks);
    assert(!gesture.Update(13000, false, pads).toggle);
    auto action = gesture.Update(13800, false, pads);
    assert(action.toggle && action.padSlot == 3 && action.padApi == 1);
    assert(!gesture.Update(15000, false, pads).toggle);
}
