// Stretch/convert blit for the DXGI Blt DDI (triton_blt_stretch).
// Fullscreen triangle; the viewport is the dst rect.  B takes the triangle's
// [0,1]x[0,1] quad UV onto the source box in normalised source-texture
// coordinates: u' = dot(uv, m.xy) + o.x, v' = dot(uv, m.zw) + o.y.  The
// matrix carries the scale and, for a rotated display mode, the quarter
// turns (ROTATE90 turns the picture a quarter turn counter-clockwise).
//
// tritonBlitShaders.h is this file compiled:
//   fxc /nologo /T vs_5_0 /E VSBlit /Vn g_tritonBlitVS /Fh vs.h tritonBlit.hlsl
//   fxc /nologo /T ps_5_0 /E PSBlit /Vn g_tritonBlitPS /Fh ps.h tritonBlit.hlsl

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VSBlit(uint id : SV_VertexID)
{
    VSOut o;
    float2 quv = float2((id << 1) & 2, id & 2);
    o.pos = float4(quv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    o.uv = quv;
    return o;
}

Texture2D    t : register(t0);
SamplerState s : register(s0);
cbuffer B : register(b0) { float4 m; float4 o; };

float4 PSBlit(VSOut i) : SV_Target
{
    float2 uv = float2(dot(i.uv, m.xy), dot(i.uv, m.zw)) + o.xy;
    return t.SampleLevel(s, uv, 0.0);
}
