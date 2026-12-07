R"hlsl(
cbuffer Camera : register(b0)
{
    row_major float4x4 currentToPrevious;
    float2 size;
    float2 jitter;
    uint hasSkin;
};
Texture2D<float> sceneDepth : register(t0);
Texture2D<float4> sceneColor : register(t1);
Texture2D<float2> skinVelocity : register(t2);
RWTexture2D<float> depth : register(u0);
RWTexture2D<float2> velocity : register(u1);
SamplerState linearClamp : register(s0);

[numthreads(8,8,1)]
void motion(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= uint2(size))) return;
    float z = sceneDepth.Load(int3(id.xy, 0));
    float2 uv = (float2(id.xy) + 0.5 - jitter) / size;
    float2 clip = uv * float2(2, -2) + float2(-1, 1);
    float4 previous = mul(float4(clip, z, 1), currentToPrevious);
    float2 oldUV = previous.xy / max(previous.w, 1e-6) * float2(0.5, -0.5) + 0.5;
    depth[id.xy] = z;
    // The near depth slice contains first-person geometry with a different projection.
    float2 fallback = z <= 0.02 || previous.w <= 0 ? float2(0, 0) : clamp(oldUV - uv, -1, 1);
    float2 skin = skinVelocity.Load(int3(id.xy, 0));
    velocity[id.xy] = hasSkin && all(abs(skin) <= 1) ? skin : fallback;
}

struct Vertex { float4 position : SV_Position; float2 uv : TEXCOORD0; };
Vertex fullscreenVertex(uint id : SV_VertexID)
{
    Vertex v;
    v.uv = float2((id << 1) & 2, id & 2);
    v.position = float4(v.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return v;
}
float4 scale(Vertex v) : SV_Target { return sceneColor.SampleLevel(linearClamp, v.uv, 0); }
float restoreDepth(Vertex v) : SV_Depth
{
    uint width, height;
    sceneDepth.GetDimensions(width, height);
    uint2 extent = uint2(width, height);
    uint2 pixel = min(uint2(v.uv * extent), extent - 1);
    return sceneDepth.Load(int3(pixel, 0));
}
)hlsl"
