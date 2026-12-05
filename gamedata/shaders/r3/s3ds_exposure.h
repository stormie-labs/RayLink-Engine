#ifndef S3DS_EXPOSURE_H
#define S3DS_EXPOSURE_H

// Exposure compensation for the engine's r2_tonemap settings (3DSS Atmos tonemap fix, ported onto
// the shader bus shaders 2026-11-26).
//
// 3DSS was tuned for the engine default r2_tonemap settings (middlegray 1.0, lowlum 0.4, amount 0.7).
// Weather / visual mods such as Atmos change these cvars, which changes the engine tonemap scale
// (s_tonemap) and with it reticle brightness and the thermal image. s3ds_exposure() recovers the scene
// luminance from the engine's tonemap scale and returns the scale the engine WOULD have produced with
// the default settings. With default cvars it returns the engine tonemap scale unchanged.
//
// The live values come from the shader bus's console lanes (bus_cvar_<console command>, filled each
// frame by the engine). An exe without the bus leaves them at zero: then the reference values are used
// and the engine scale is returned unchanged.
// r2_tonemap off makes the engine use amount 0 (r4_rendertarget_phase_luminance), so the lane for the
// on/off switch is read too.

uniform float4 bus_cvar_r2_tonemap;             // .x: 1 on, 0 off
uniform float4 bus_cvar_r2_tonemap_middlegray;  // .x
uniform float4 bus_cvar_r2_tonemap_lowlum;      // .x
uniform float4 bus_cvar_r2_tonemap_amount;      // .x

// Reference settings 3DSS was tuned for (also the fallback if the lanes are unavailable).
#define S3DS_TM_REF_MIDDLEGRAY 1.0
#define S3DS_TM_REF_LOWLUM     0.4
#define S3DS_TM_REF_AMOUNT     0.7

float s3ds_exposure()
{
	float tm = s_tonemap.Load(int3(0, 0, 0)).x;

	float middlegray = bus_cvar_r2_tonemap_middlegray.x;
	float lowlum     = bus_cvar_r2_tonemap_lowlum.x;
	float amount     = bus_cvar_r2_tonemap.x > 0.5 ? bus_cvar_r2_tonemap_amount.x : 0.0;

	// An unbound lane reads as zero; a valid middlegray is always above zero.
	if (middlegray < 1e-4)
	{
		middlegray = S3DS_TM_REF_MIDDLEGRAY;
		lowlum     = S3DS_TM_REF_LOWLUM;
		amount     = S3DS_TM_REF_AMOUNT;
	}

	float3 mg_user = lerp(float3(1.0, 0.0, 1.0), float3(middlegray, 1.0, lowlum), amount);
	float3 mg_ref  = lerp(float3(1.0, 0.0, 1.0),
	                      float3(S3DS_TM_REF_MIDDLEGRAY, 1.0, S3DS_TM_REF_LOWLUM),
	                      S3DS_TM_REF_AMOUNT);

	// amount == 0 (or r2_tonemap off) makes the engine scale constant, so luminance cannot be recovered.
	if (mg_user.y < 1e-3)
		return mg_ref.x / (mg_ref.y + mg_ref.z);

	float lum = max((mg_user.x / max(tm, 1e-4) - mg_user.z) / mg_user.y, 0.0);
	return mg_ref.x / (lum * mg_ref.y + mg_ref.z);
}

// Lit reticle colours, brighter and more saturated (user, Nov 27: "after the recent shader changes the scope reticle
// colors now appear muted. can we bump those colors to look more vibrant?"). For the reticle's illuminated layers (the
// mark colour, the flatten colours), before the tonemap; black (illumination off) stays black. 1.0, 1.0: as before.
#define S3DS_RETICLE_SATURATION 1.35
#define S3DS_RETICLE_BRIGHTNESS 1.58125 // +15% (user, Dec 1: 1.375 x 1.15)

float3 s3ds_vivid(float3 c)
{
	float l = dot(c, float3(0.299, 0.587, 0.114));
	return max(lerp(l.xxx, c, S3DS_RETICLE_SATURATION), 0.0) * S3DS_RETICLE_BRIGHTNESS;
}

#endif
