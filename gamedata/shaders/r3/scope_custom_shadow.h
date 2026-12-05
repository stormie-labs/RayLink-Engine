/*
	=====================================================================
	Addon      : Shader 3D Scopes
	Link       : https://www.moddb.com/mods/stalker-anomaly/addons/shader-3d-scopes
	Authors    : LVutner, party_50
	PiP Author : m22

	God-Queen who fixed everything: MsPizza727

	All credit to original authors.
	=====================================================================
*/

#include "scope_3dss_common.h"
#include "svp_hooks_shadow.h"

float scope_custom_shadow(v_out I, Scope S) {
	if (svp_physical_optics_active() && RETICLE_TYPE != RT_FLAT_SCREEN) {
        float2 lens_tc = svp_scope_lens_tc(S.w_P);
        float4 tunnel = svp_profiled_tunneling_shadow(lens_tc + svp_scope_tunneling_offset());
        float transmission = svp_exit_pupil_transmission(lens_tc);
        return max(svp_field_stop_alpha(S), 1.0 - (1.0 - tunnel.a) * transmission);
    }
    float RETICLE_SIZE = S3DS_OPTICS.x;
	float EYE_RELIEF = S3DS_OPTICS.y;
	float EXIT_PUPIL = S3DS_OPTICS.z;
	int FFP = S3DS_OPTICS.w;
	
	float REFLECTION_HUE = S3DS_LENS.x;
	int MIN_ZOOM_1X = S3DS_LENS.z;
	
	float DIRT_INTENSITY = S3DS_IMAGE.z;
	float CHROMA_POWER = S3DS_IMAGE.w;
	
	float RETICLE_PROJECT = 10;
	float SHADOW_WIDTH = 0.15;
	
	if (RETICLE_TYPE == RT_FLAT_SCREEN)
		RETICLE_PROJECT = 0;

	float current_zoom = (curMag()) * 0.4 + 1.0;
	float zoom_part = zoomPercent();
	float3x3 TBN;
	TBN = cotangent_frame(S.v_N + 0.0039, S.v_P + 0.0039, S.tc0.xy);
	
	float3 V_tangent = normalize(float3(dot(-I.v_P, TBN[0]), dot(-I.v_P, TBN[1]), dot(-I.v_P, TBN[2])));
	
	if (!SETTING(SETTINGS, ST_CHROMATISM)) {
		CHROMA_POWER = 0;
	}
	
	float lum = current_lum();

	// Sight reticle
	float2 exit_pupil_tc = S.exit_pupil;

	// Specter switch shadow
	float4 zoom_switch_shadow = float4(0, 0, 0, 0);
	if (RETICLE_TYPE == RT_SPECTER)
	{
		zoom_switch_shadow = sample_zoom_switch_shadow(S.ffp);
	}

	float offset = distance(S.exit_pupil, S.sfp) + 1.0;
	offset = pow(offset,1.2);

	// Parallax shadow
	exit_pupil_tc = project(I.tc0, (V_tangent.xy * mas_scale()), -EYE_RELIEF, EXIT_PUPIL * (SETTING(SETTINGS, ST_SEE_THROUGH) ? 1 : m_hud_params.x));
	float4 shadow_texture = sample_shadow(exit_pupil_tc, SHADOW_WIDTH + 0.02 * (current_zoom - 1));
	if (!SETTING(SETTINGS, ST_PARALLAX_SHADOW)) {
		shadow_texture *= 1 - m_hud_params.x;
	}
	if (RETICLE_TYPE == RT_SCREEN || RETICLE_TYPE == RT_FLAT_SCREEN)
	{
		shadow_texture = float4(0, 0, 0, 0);
	}
	
	shadow_texture = svp_shadow_soften(shadow_texture);
	return max(svp_field_stop_alpha(S), rgba_blend(zoom_switch_shadow, shadow_texture).a);
}