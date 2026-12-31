#pragma once

#include <cmath>

// Steam 1.21 cb0[31].xy is PREVIOUS minus CURRENT Halton sample,
// not the current projection offset. The observed eight-frame cycle includes
// (-.5, -.33) twice. Track possible phases, rather than assuming frame % 8:
// menus, no-velocity draws and missed passes can start us anywhere in it.
class JitterPhase
{
    struct Point { float x, y; };
    static constexpr Point samples[] = {
        { 0.0000f, -0.165f }, {-0.2500f,  0.165f },
        { 0.2500f, -0.385f }, {-0.3750f, -0.055f },
        { 0.1250f,  0.275f }, {-0.1250f, -0.275f },
        { 0.3750f,  0.055f }, {-0.4375f,  0.385f },
    };
    unsigned candidates = 0;

public:
    void Reset() { candidates = 0; }

    bool Decode(float dx, float dy, float& x, float& y, bool& discontinuity)
    {
        unsigned matches = 0;
        for (unsigned i = 0; i < 8; ++i)
        {
            const Point prev = samples[(i + 7) % 8];
            if (std::abs(prev.x - samples[i].x - dx) < 0.005f &&
                std::abs(prev.y - samples[i].y - dy) < 0.005f)
                matches |= 1u << i;
        }
        const unsigned next = (candidates << 1) | (candidates >> 7);
        discontinuity = candidates && !(next & matches);
        candidates = (next & matches) ? next & matches : matches;
        for (unsigned i = 0; i < 8; ++i)
        {
            if (candidates != (1u << i)) continue;
            // Raster displacement in render pixels (D3D texture Y points down).
            x = samples[i].x;
            y = -samples[i].y;
            return true;
        }
        return false; // unknown or ambiguous: leave native TAA alone
    }
};
