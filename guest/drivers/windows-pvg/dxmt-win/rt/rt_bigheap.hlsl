// SPDX-License-Identifier: MIT
//
// Large shader-visible descriptor heap (500,000+ SRV entries) DXR test (lib_6_3):
//   Indexes an unbounded Texture2D[] descriptor table up to index 499,999.
// Global root signature:
//   0: t0 (space0) TLAS (root SRV)
//   1: u0 (space0) RWStructuredBuffer<uint> output (root UAV)
//   2: b0 (space0) 4x uint32 root constants (width, height, mask, mode)
//   3: descriptor table SRV t0 (space1), unbounded (500k entries)
//   4: descriptor table Sampler s0 (space0), 1 entry
//   5: t1 (space0) StructuredBuffer<uint> gIndexLut (root SRV: 16 heap indices)

RaytracingAccelerationStructure gScene : register(t0, space0);
StructuredBuffer<uint> gIndexLut : register(t1, space0);
RWStructuredBuffer<uint> gOut : register(u0, space0);
Texture2D<float4> gHeapTex[] : register(t0, space1);
SamplerState gSamp : register(s0, space0);

cbuffer BigHeapParams : register(b0, space0)
{
	uint gWidth;
	uint gHeight;
	uint gMask;
	uint gMode;
};

struct HeapPayload {
	float4 color;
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
void BigHeapRG()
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

	HeapPayload p;
	p.color = float4(0.0f, 0.0f, 0.0f, 1.0f);

	TraceRay(gScene, RAY_FLAG_NONE, gMask ? gMask : 0xFFu, 0, 1, 0, ray, p);
	gOut[px.y * gWidth + px.x] = pack_rgba8(p.color);
}

[shader("miss")]
void BigHeapMiss(inout HeapPayload p)
{
	p.color = float4(0.05f, 0.07f, 0.11f, 1.0f);
}

[shader("closesthit")]
void BigHeapCH(inout HeapPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	uint id = InstanceID() & 15u;
	uint heapIdx = gIndexLut[id];
	float2 uv = float2(0.15f + 0.70f * attr.barycentrics.x, 0.15f + 0.70f * attr.barycentrics.y);
	float4 sampleCol = gHeapTex[NonUniformResourceIndex(heapIdx)].SampleLevel(gSamp, uv, 0.0f);
	p.color = float4(sampleCol.rgb, 1.0f);
}
