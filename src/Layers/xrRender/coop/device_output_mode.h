#pragma once

namespace coop_render
{
// The 10-bit format is reserved for a chain that successfully selected PQ. Consumers
// read it only after output negotiation and before the next resize.
template<class Hardware>
bool hdr10_active(const Hardware& hw)
{
#ifdef USE_DX11
    return hw.m_ChainDesc.Format == DXGI_FORMAT_R10G10B10A2_UNORM;
#else
    (void)hw;
    return false;
#endif
}
}
