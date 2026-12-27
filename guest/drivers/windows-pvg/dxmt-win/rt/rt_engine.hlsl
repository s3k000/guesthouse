// SPDX-License-Identifier: MIT
//
// Engine-style DXR library (lib_6_3):
//   - AddMtRG / AddMtMiss / AddMtCH_0..3: multithreaded AddToStateObject collections
//     and per-frame SBT rewriting with 16-byte local root constants.
// Global root signature:
//   t0: TLAS (root SRV)
//   u0: RWStructuredBuffer<uint> RGBA8 output (root UAV)
//   b0: 4x uint32 root constants (width, height, mask, mode)
// Local root signature (hit groups):
//   b1: float4 gMatColor

RaytracingAccelerationStructure gScene : register(t0);
RWStructuredBuffer<uint> gOut : register(u0);

cbuffer EngineParams : register(b0)
{
	uint gWidth;
	uint gHeight;
	uint gMask;
	uint gMode;
};

cbuffer LocalMat : register(b1)
{
	float4 gMatColor;
};

struct EngPayload {
	float4 color;
	uint hit;
};

static uint pack_rgba8(float4 c)
{
	uint r = (uint)round(saturate(c.r) * 255.0f);
	uint g = (uint)round(saturate(c.g) * 255.0f);
	uint b = (uint)round(saturate(c.b) * 255.0f);
	uint a = (uint)round(saturate(c.a) * 255.0f);
	return r | (g << 8) | (b << 16) | (a << 24);
}

[shader("raygeneration")]
void AddMtRG()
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

	EngPayload p;
	p.color = float4(0.0f, 0.0f, 0.0f, 1.0f);
	p.hit = 0u;

	TraceRay(gScene, RAY_FLAG_NONE, gMask ? gMask : 0xFFu, 0, 1, 0, ray, p);
	gOut[px.y * gWidth + px.x] = pack_rgba8(p.color);
}

[shader("miss")]
void AddMtMiss(inout EngPayload p)
{
	p.color = float4(0.05f, 0.07f, 0.12f, 1.0f);
	p.hit = 0u;
}

[shader("closesthit")]
void AddMtCH_0(inout EngPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	float s = 0.78f + 0.22f * attr.barycentrics.x;
	p.color = float4(saturate(gMatColor.rgb * s), 1.0f);
	p.hit = 1u;
}

[shader("closesthit")]
void AddMtCH_1(inout EngPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	float stripe = frac(attr.barycentrics.y * 4.0f) < 0.5f ? 1.0f : 0.55f;
	p.color = float4(saturate(gMatColor.rgb * stripe), 1.0f);
	p.hit = 1u;
}

[shader("closesthit")]
void AddMtCH_2(inout EngPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	float diag = frac((attr.barycentrics.x + attr.barycentrics.y) * 4.0f) < 0.5f ? 1.0f : 0.60f;
	p.color = float4(saturate(gMatColor.rgb * diag + float3(0.05f, 0.05f, 0.05f)), 1.0f);
	p.hit = 1u;
}

[shader("closesthit")]
void AddMtCH_3(inout EngPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	uint cx = (uint)(attr.barycentrics.x * 4.0f);
	uint cy = (uint)(attr.barycentrics.y * 4.0f);
	float chk = ((cx ^ cy) & 1u) != 0u ? 1.0f : 0.50f;
	p.color = float4(saturate(gMatColor.rgb * chk + float3(0.08f, 0.02f, 0.08f)), 1.0f);
	p.hit = 1u;
}
