#include "../xrRenderPC_R4/stdafx.h"
#include "../xrRenderDX12/Device.h"
#include "Fsr.h"
#include "../xrRenderDX12/Scene/Context.h"
#include "Scene.h"
#include "GeometrySampler.h"
#include "Settings.h"
#include "../xrRender/SkeletonCustom.h"
#include "SceneSkin.h"
#include "SkinMotion.h"
#include "../../xrEngine/coop/coop_lens_view.h"

namespace RayLinkFsr
{
namespace
{
Targets targets{};
dx12::scene::RenderTargetView* displayColor{};
dx12::scene::DepthStencilView* displayDepth{};
bool scene{}, temporalScene{};
float jitterX{}, jitterY{}, sceneBias{};

void log(const char* message) { Msg("* [temporal] %s", message); }

void selectScene()
{
    scene = true;
    displayColor = HW.pBaseRT;
    displayDepth = HW.pBaseZB;
    HW.pBaseRT = targets.color;
    HW.pBaseZB = targets.depth;
}

void selectDisplay()
{
    scene = temporalScene = false;
    HW.pBaseRT = displayColor;
    HW.pBaseZB = displayDepth;
    RImplementation.Target->u_setrt(Device.dwWidth, Device.dwHeight, HW.pBaseRT, nullptr, nullptr, HW.pBaseZB);
    RImplementation.rmNormal();
}
}

unsigned SceneWidth() { return scene ? targets.width : Device.dwWidth; }
unsigned SceneHeight() { return scene ? targets.height : Device.dwHeight; }
bool Temporal() { return temporalScene && upscaleActive; }

void BindContactHistory(dx12::ContactHistory& history, unsigned group)
{
    if (!dx12::ContactEnabled()) return;
    auto* constant = RCache.get_c("rl_contact_history");
    if (!constant) return;
    const bool active = Temporal() && upscaleActive == Fsr;
    const auto offset = history.Advance(group, Device.dwFrame, active, HistoryReset(),
        jitterX / float(SceneWidth()), jitterY / float(SceneHeight()));
    RCache.set_c(constant, offset.u, offset.v, offset.reset ? 1.f : 0.f, 0.f);
}

float GeometryMipBias()
{
    if (!sceneBias || !Temporal() ||
        RImplementation.phase != RImplementation.PHASE_NORMAL ||
        RCache.get_ZB() != HW.pBaseZB || RCache.get_RT() != RImplementation.Target->rt_Position->pRT)
        return 0.f;
    return sceneBias;
}

void RecordSkin(CKinematics* Parent, ref_geom& hGeom, unsigned weights, unsigned first, unsigned countIndices)
{
    // Replay only visible G-buffer geometry. Shadow and auxiliary draws have other projections.
    if (RayLinkFsr::SkinMotion::Recording() &&
        RImplementation.phase == RImplementation.PHASE_NORMAL && RCache.get_ZB() == HW.pBaseZB &&
        RCache.get_RT() == RImplementation.Target->rt_Position->pRT)
    {
        D3D11_VIEWPORT viewport{};
        UINT count = 1;
        HW.pContext->RSGetViewports(&count, &viewport);
        Fmatrix clip;
        clip.mul(Device.mFullTransform, RCache.xforms.m_w);
        if (count == 1)
            RayLinkFsr::SkinMotion::Draw(Parent, hGeom->vb, hGeom->ib, hGeom->vb_stride, weights,
                first, countIndices, Parent->LL_BoneCount(),
                [](void* owner, unsigned index, float* rows)
                {
                    const Fmatrix& m = static_cast<CKinematics*>(owner)->LL_GetTransform_R(u16(index));
                    const float affine[] = {m._11, m._21, m._31, m._41, m._12, m._22, m._32, m._42,
                        m._13, m._23, m._33, m._43};
                    memcpy(rows, affine, sizeof(affine));
                }, &clip._11, &RCache.xforms.m_wvp._11, viewport);
    }
}

void Allocate()
{
    targets = {};
    auto* device = dx12::Device();
    const bool incompatible = RImplementation.o.dx10_msaa || RImplementation.o.dx11_hdr10 ||
        HW.m_ChainDesc.Format != DXGI_FORMAT_R8G8B8A8_UNORM;
    UpdateXeSSAvailability(incompatible ? nullptr : device);
    if (!device || (!upscaler && !framegen)) return;
    if (incompatible)
    {
        log("Temporal effects unavailable with the current display format or multisampling. Using native rendering");
        return;
    }
    targets = Initialize(HW.pContext,
        Device.dwWidth, Device.dwHeight, HW.m_ChainDesc.Format, log);
    if (targets.color)
    {
        Msg("* [temporal] scene %ux%u, display %ux%u", targets.width, targets.height,
            Device.dwWidth, Device.dwHeight);
        selectScene();
    }
}

void FinishAllocation()
{
    if (scene) selectDisplay();
}

void BeginScene(bool temporal)
{
    if (!targets.color || FAILED(PrepareScene())) return;
    selectScene();
    RImplementation.Target->u_setrt(SceneWidth(), SceneHeight(), HW.pBaseRT, nullptr, nullptr, HW.pBaseZB);
    RImplementation.rmNormal();
    temporalScene = temporal && !Device.m_SecondViewport.IsSVPFrame();
    jitterX = jitterY = 0;
    // The lens view draws inside the frame before the main camera: no jitter, no provider frame, the main history stays.
    if (!temporal || coop::lens_view::drawing()) return;
    Camera camera{};
    memcpy(camera.viewProjection, &Device.mFullTransform, sizeof(camera.viewProjection));
    memcpy(camera.projection, &Device.mProject, sizeof(camera.projection));
    memcpy(camera.view, &Device.mView, sizeof(camera.view));
    memcpy(camera.position, &Device.vCameraPosition, sizeof(camera.position));
    memcpy(camera.up, &Device.vCameraTop, sizeof(camera.up));
    memcpy(camera.right, &Device.vCameraRight, sizeof(camera.right));
    memcpy(camera.forward, &Device.vCameraDirection, sizeof(camera.forward));
    const auto& projection = Device.mProject;
    camera.nearPlane = -projection._43 / projection._33;
    camera.farPlane = -projection._43 / (projection._33 - 1.f);
    camera.verticalFov = 2.f * atanf(1.f / projection._22);
    camera.milliseconds = Device.fTimeDelta * 1000.f;
    camera.frame = Device.dwFrame;
    camera.alternateView = !temporalScene;
    camera.scopeActive = Device.m_SecondViewport.IsSVPActive();
    camera.scopeOverlay = scope_3D_fake_enabled != 0;
    Start(camera, jitterX, jitterY);
    sceneBias = 0.f;
    if (upscaleActive == Fsr) sceneBias = RecommendedBias(targets.width, Device.dwWidth);
    else if (upscaleActive == Xess && targets.width < Device.dwWidth)
        sceneBias = std::log2(float(targets.width) / float(Device.dwWidth));
    RCache.set_xform_project(Device.mProject);
}

bool JitterProjection(Fmatrix& projection)
{
    if (!Temporal()) return false;
    // Only jitter the game camera. Shadow maps and orthographic UI keep their own projections.
    if (projection._34 != Device.mProject._34 || projection._44 != Device.mProject._44 ||
        projection._11 != Device.mProject._11 || projection._22 != Device.mProject._22)
        return false;
    projection._31 += 2.f * jitterX / float(targets.width);
    projection._32 -= 2.f * jitterY / float(targets.height);
    return true;
}

void EndScene(bool temporal)
{
    if (!scene) return;
    selectDisplay();
    RCache.set_xform_project(Device.mProject);
    const bool resolved = coop::lens_view::drawing() ? ResolveSideView(HW.pBaseRT) : Resolve(HW.pBaseRT, temporal);
    if (!resolved) log("Could not resolve scene to the display");
    if (!ResolveDepth(HW.pBaseZB, temporal)) log("Could not restore display depth");
}
}
