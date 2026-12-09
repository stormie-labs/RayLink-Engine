#pragma once

namespace dx12
{
struct FarSunTimings { unsigned frames{}, saved{}, reused{}, failures{}; };
void SetFarSunTimings(unsigned frames, unsigned saved, unsigned reused, unsigned failures);
}
