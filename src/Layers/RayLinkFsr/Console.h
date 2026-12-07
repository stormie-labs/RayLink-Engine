#pragma once

#define RAYLINK_FSR_CONSOLE
#include "Settings.h"
#undef RAYLINK_FSR_CONSOLE

class CCC_ActiveEffect final : public CCC_Token
{
public:
    using CCC_Token::CCC_Token;
    void Execute(LPCSTR) override { Msg("%s is read-only", Name()); }
    void Save(IWriter*) override {}
};

class CCC_EffectCapability final : public CCC_Integer
{
public:
    using CCC_Integer::CCC_Integer;
    void Execute(LPCSTR) override { Msg("%s is read-only", Name()); }
    void Save(IWriter*) override {}
};

static void RegisterTemporalCommands()
{
    CMD3(CCC_Token, "r4_upscaler", &RayLinkFsr::upscaler, RayLinkFsr::effects);
    CMD3(CCC_Token, "r4_upscaler_quality", &RayLinkFsr::quality, RayLinkFsr::qualities);
    CMD4(CCC_Float, "r4_upscaler_sharpness", &RayLinkFsr::sharpness, 0.f, 1.f);
    CMD3(CCC_Token, "r4_framegen", &RayLinkFsr::framegen, RayLinkFsr::effects);
    CMD3(CCC_Token, "r4_reflex", &RayLinkFsr::reflex, RayLinkFsr::reflexModes);
    CMD4(CCC_Integer, "r4_dlss_multiplier", &RayLinkFsr::dlssMultiplier, 2, 6);
    CMD3(CCC_ActiveEffect, "r4_upscaler_active", &RayLinkFsr::upscaleActive, RayLinkFsr::effects);
    CMD3(CCC_ActiveEffect, "r4_framegen_active", &RayLinkFsr::generationActive, RayLinkFsr::effects);
    CMD3(CCC_ActiveEffect, "r4_reflex_active", &RayLinkFsr::reflexActive, RayLinkFsr::reflexModes);
    CMD4(CCC_EffectCapability, "r4_nvidia_build", &RayLinkFsr::nvidiaBuild, 0, 1);
    CMD4(CCC_EffectCapability, "r4_dlss_available", &RayLinkFsr::dlssAvailable, 0, 1);
    CMD4(CCC_EffectCapability, "r4_dlss_fg_max", &RayLinkFsr::dlssFgMax, 0, 6);
    CMD4(CCC_EffectCapability, "r4_reflex_available", &RayLinkFsr::reflexAvailable, 0, 1);
}
