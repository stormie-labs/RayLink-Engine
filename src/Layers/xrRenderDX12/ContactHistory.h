#pragma once

namespace dx12
{
inline bool ContactEnabled()
{
    static const bool enabled = [] {
        char value[2]{};
        return GetEnvironmentVariableA("RAYLINK_DX12_CONTACT_HISTORY", value, sizeof(value)) == 1 && value[0] == '1';
    }();
    return enabled;
}

// The directional pass and the two local light groups write separate histories.
// Render target recreation drops all three, even at the same resolution.
class ContactHistory
{
    struct Sample
    {
        unsigned frame{};
        float u{}, v{};
        bool valid{};
    };
    Sample samples[3]{};

public:
    struct Offset { float u, v; bool reset; };

    Offset Advance(unsigned group, unsigned frame, bool active, bool cut, float u, float v)
    {
        const auto last = samples[group];
        samples[group] = {frame, u, v, active};
        if (!active) return {};
        if (cut || !last.valid || frame != last.frame + 1) return {0, 0, true};
        return {last.u, last.v, false};
    }

    bool NeedsDepth(unsigned frame) const
    {
        for (const auto& sample : samples)
            if (sample.valid && sample.frame == frame) return true;
        return false;
    }
};
}
