R"hlsl(
cbuffer Pose : register(b0)
{
    row_major float4x4 rasterClip;
    row_major float4x4 currentClip;
    row_major float4x4 previousClip;
    uint weights;
    uint boneCount;
    uint2 padding;
    float4 palette[1536];
};
Texture2D<float> sceneDepth : register(t0);

struct Vertex
{
    float4 position : POSITION;
    uint normal : NORMAL;
    uint tangent : TANGENT;
    uint binormal : BINORMAL;
    float2 pair : TEXCOORD0;
    uint packed : TEXCOORD1;
};
struct SkinOutput
{
    float4 position : SV_Position;
    float4 current : TEXCOORD0;
    float4 previous : TEXCOORD1;
};

float3 transformBone(float4 p, uint row)
{
    return float3(dot(p, palette[row]), dot(p, palette[row + 1]), dot(p, palette[row + 2]));
}

SkinOutput skin(Vertex v)
{
    // FSkinned.cpp stores bone indices as row offsets into a three-row palette.
    uint4 offsets = 0;
    float4 blend = float4(1,0,0,0);
    float3 w = float3(v.normal >> 24, v.tangent >> 24, v.binormal >> 24) / 255.0;
    if (weights == 1) offsets.x = v.normal >> 24;
    else if (weights == 2)
    {
        offsets.xy = uint2(v.pair);
        blend.xy = float2(1 - w.x, w.x);
    }
    else if (weights == 3)
    {
        offsets.xyz = uint3(uint2(v.pair), v.binormal >> 24);
        blend.xyz = float3(w.xy, 1 - w.x - w.y);
    }
    else
    {
        offsets = uint4(v.packed >> 16, v.packed >> 8, v.packed, v.packed >> 24) & 255;
        blend = float4(w, 1 - w.x - w.y - w.z);
    }
    float3 now = 0, old = 0;
    [loop] for (uint i = 0; i < weights; ++i)
    {
        uint row = min(offsets[i] / 3, boneCount - 1) * 6;
        now += blend[i] * transformBone(v.position, row);
        old += blend[i] * transformBone(v.position, row + 3);
    }
    SkinOutput output;
    output.position = mul(float4(now, 1), rasterClip);
    output.current = mul(float4(now, 1), currentClip);
    output.previous = mul(float4(old, 1), previousClip);
    return output;
}

float2 velocity(SkinOutput input) : SV_Target
{
    // Compare against the completed G-buffer. This also rejects alpha-cutout holes.
    float z = sceneDepth.Load(int3(input.position.xy, 0));
    if (abs(z - input.position.z) > 0.000002 || min(input.current.w, input.previous.w) <= 0) discard;
    float2 delta = input.previous.xy / input.previous.w - input.current.xy / input.current.w;
    return clamp(delta * float2(0.5, -0.5), -1, 1);
}
)hlsl"
