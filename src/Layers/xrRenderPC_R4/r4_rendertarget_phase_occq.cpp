#include "stdafx.h"
#include "../RayLinkFsr/Scene.h"

void CRenderTarget::phase_occq()
{
	if (!RImplementation.o.dx10_msaa)
		u_setrt(RayLinkFsr::SceneWidth(), RayLinkFsr::SceneHeight(), HW.pBaseRT,NULL,NULL, HW.pBaseZB);
	else
		u_setrt(RayLinkFsr::SceneWidth(), RayLinkFsr::SceneHeight(),NULL,NULL,NULL, rt_MSAADepth->pZRT);
	RCache.set_Shader(s_occq);
	RCache.set_CullMode(CULL_CCW);
	RCache.set_Stencil(TRUE, D3DCMP_LESSEQUAL, 0x01, 0xff, 0x00);
	RCache.set_ColorWriteEnable(FALSE);
}
