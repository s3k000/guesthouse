// SPDX-License-Identifier: MIT
//
// Bindless texture sampling (SampleLevel in ClosestHit) and alpha-textured
// AnyHit DXR 1.0 shader library (lib_6_3) for d3d12rt rt_tex_sample.

RaytracingAccelerationStructure gScene : register(t0);
RWStructuredBuffer<uint> gOut : register(u0);

cbuffer TexCB : register(b0)
{
	uint gWidth;
	uint gHeight;
	uint gMask;
	uint gMode;
};

Texture2D<float4> gBindlessTex[] : register(t0, space1);
SamplerState gSamp : register(s0);

struct TexPayload {
	float4 color;
	uint hit;
	uint instId;
};

static uint pack_rgba8(float4 c)
{
	uint r = (uint)round(saturate(c.r) * 255.0f);
	uint g = (uint)round(saturate(c.g) * 255.0f);
	uint b = (uint)round(saturate(c.b) * 255.0f);
	uint a = (uint)round(saturate(c.a) * 255.0f);
	return r | (g << 8) | (b << 16) | (a << 24);
}

static float2 quad_uv(uint primIdx, float2 bary)
{
	// Two triangles forming [0,1]^2:
	//   tri 0: (0,0), (1,0), (1,1) -> uv = (bary.x + bary.y, bary.y)
	//   tri 1: (0,0), (1,1), (0,1) -> uv = (bary.x, bary.x + bary.y)
	if ((primIdx & 1u) == 0u)
		return float2(bary.x + bary.y, bary.y);
	return float2(bary.x, bary.x + bary.y);
}

[shader("raygeneration")]
void TexRG()
{
	uint2 px = DispatchRaysIndex().xy;
	if (px.x >= gWidth || px.y >= gHeight)
		return;
	float u = ((float)px.x + 0.5f) / (float)gWidth * 2.0f - 1.0f;
	float v = 1.0f - ((float)px.y + 0.5f) / (float)gHeight * 2.0f;

	RayDesc ray;
	ray.Origin = float3(u, v, -1.0f);
	ray.Direction = float3(0.0f, 0.0f, 1.0f);
	ray.TMin = 0.001f;
	ray.TMax = 10.0f;

	TexPayload p;
	p.color = float4(0.05f, 0.06f, 0.09f, 1.0f);
	p.hit = 0u;
	p.instId = 0xFFFFu;

	TraceRay(gScene, RAY_FLAG_NONE, gMask, 0, 1, 0, ray, p);
	gOut[px.y * gWidth + px.x] = pack_rgba8(p.color);
}

[shader("miss")]
void TexMiss(inout TexPayload p)
{
	p.color = float4(0.05f, 0.06f, 0.09f, 1.0f);
	p.hit = 0u;
}

[shader("anyhit")]
void TexAH(inout TexPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	float2 uv = quad_uv(PrimitiveIndex(), attr.barycentrics);
	float4 texel = gBindlessTex[NonUniformResourceIndex(3u)].SampleLevel(gSamp, uv, 0.0f);
	if (texel.a < 0.5f)
		IgnoreHit();
}

[shader("closesthit")]
void TexCH(inout TexPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	uint iid = InstanceID();
	uint texIdx = (iid < 4u) ? iid : 0u;
	float lod = (iid == 1u) ? 1.0f : 0.0f;
	float2 uv = quad_uv(PrimitiveIndex(), attr.barycentrics);
	float4 s = gBindlessTex[NonUniformResourceIndex(texIdx)].SampleLevel(gSamp, uv, lod);
	// Distinguish back quad (iid == 4) visible through alpha cutout by tinting slightly
	if (iid == 4u)
		s.rgb = s.rgb * float3(0.45f, 0.85f, 1.0f);
	p.color = float4(s.rgb, 1.0f);
	p.hit = 1u;
	p.instId = iid;
}
