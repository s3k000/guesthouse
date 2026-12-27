// SPDX-License-Identifier: MIT
//
// Nested & cumulative loop tests exceeding 4096 total iterations (lib_6_3):
//   - Q0 (TL): RayGen 80x80 (=6400) nested loop, runtime bound from gParams.z
//   - Q1 (TR): Closest-Hit 80x80 (=6400) nested loop
//   - Q2 (BL): Any-Hit 80x80 (=6400) nested loop followed by conditional IgnoreHit()
//   - Q3 (BR): RayGen calls TraceRay 24 times; Closest-Hit runs 256-step loop (6144 total)
// Global root signature:
//   0: t0 TLAS (root SRV)
//   1: u0 RWStructuredBuffer<uint> gOut (root UAV)
//   2: b0 LoopCB (4 root 32-bit constants: w, h, loopN=80, multiN=24)

RaytracingAccelerationStructure gScene : register(t0);
RWStructuredBuffer<uint> gOut : register(u0);

cbuffer LoopCB : register(b0)
{
	uint4 gParams; /* x=w, y=h, z=loopN (80), w=multiN (24) */
};

struct LoopPayload {
	float4 color;
	uint count;
};

static uint pack_rgba8(float4 c)
{
	uint r = (uint)round(saturate(c.r) * 255.0f);
	uint g = (uint)round(saturate(c.g) * 255.0f);
	uint b = (uint)round(saturate(c.b) * 255.0f);
	uint a = (uint)round(saturate(c.a) * 255.0f);
	return r | (g << 8) | (b << 16) | (a << 24);
}

static uint run_nested_80x80(uint N, uint sx, uint sy, out uint steps)
{
	uint acc = 0u;
	steps = 0u;
	[loop]
	for (uint i = 0u; i < N; i++) {
		[loop]
		for (uint j = 0u; j < N; j++) {
			acc += ((i * 7u + j * 13u + sx + sy) & 15u);
			steps++;
		}
	}
	return acc;
}

[shader("raygeneration")]
void LoopRG()
{
	uint2 px = DispatchRaysIndex().xy;
	uint w = gParams.x, h = gParams.y;
	if (px.x >= w || px.y >= h)
		return;
	uint hw = w >> 1, hh = h >> 1;
	uint N = gParams.z;
	uint M = gParams.w;

	/* Q0 (top-left): RayGen nested loop > 4096 steps */
	if (px.x < hw && px.y < hh) {
		uint steps = 0u;
		uint acc = run_nested_80x80(N, px.x, px.y, steps);
		bool ok = (steps == N * N);
		float r = ok ? (0.75f + 0.20f * ((float)(acc & 31u) / 31.0f)) : 0.10f;
		float g = ok ? (0.30f + 0.55f * ((float)px.x / (float)hw)) : 0.05f;
		float b = ok ? (0.25f + 0.55f * ((float)px.y / (float)hh)) : 0.05f;
		gOut[px.y * w + px.x] = pack_rgba8(float4(r, g, b, 1.0f));
		return;
	}

	/* Q1 (top-right): Closest-Hit nested loop > 4096 steps */
	if (px.x >= hw && px.y < hh) {
		float u = ((float)(px.x - hw) + 0.5f) / (float)hw;
		float v = ((float)px.y + 0.5f) / (float)hh;
		RayDesc ray;
		ray.Origin = float3(u, v, -1.0f);
		ray.Direction = float3(0.0f, 0.0f, 1.0f);
		ray.TMin = 0.001f;
		ray.TMax = 10.0f;
		LoopPayload p;
		p.color = float4(0.05f, 0.05f, 0.05f, 1.0f);
		p.count = 0u;
		TraceRay(gScene, RAY_FLAG_NONE, 0x01u, 0, 1, 0, ray, p);
		gOut[px.y * w + px.x] = pack_rgba8(p.color);
		return;
	}

	/* Q2 (bottom-left): Any-Hit nested loop > 4096 followed by conditional IgnoreHit() */
	if (px.x < hw && px.y >= hh) {
		float u = ((float)px.x + 0.5f) / (float)hw;
		float v = ((float)(px.y - hh) + 0.5f) / (float)hh;
		RayDesc ray;
		ray.Origin = float3(u, v, -1.0f);
		ray.Direction = float3(0.0f, 0.0f, 1.0f);
		ray.TMin = 0.001f;
		ray.TMax = 10.0f;
		LoopPayload p;
		p.color = float4(0.05f, 0.05f, 0.05f, 1.0f);
		p.count = 0u;
		TraceRay(gScene, RAY_FLAG_NONE, 0x02u, 0, 1, 0, ray, p);
		gOut[px.y * w + px.x] = pack_rgba8(p.color);
		return;
	}

	/* Q3 (bottom-right): 24 TraceRay calls x 256-step CH loop = 6144 cumulative steps */
	{
		float u = ((float)(px.x - hw) + 0.5f) / (float)hw;
		float v = ((float)(px.y - hh) + 0.5f) / (float)hh;
		uint totalCount = 0u;
		uint accSum = 0u;
		[loop]
		for (uint k = 0u; k < M; k++) {
			RayDesc ray;
			ray.Origin = float3(u, v, -1.0f);
			ray.Direction = float3(0.0f, 0.0f, 1.0f);
			ray.TMin = 0.001f;
			ray.TMax = 10.0f;
			LoopPayload p;
			p.color = float4(0.0f, 0.0f, 0.0f, 1.0f);
			p.count = k;
			TraceRay(gScene, RAY_FLAG_NONE, 0x04u, 0, 1, 0, ray, p);
			if (p.count == 256u) {
				totalCount++;
				accSum += (uint)round(p.color.r * 15.0f);
			}
		}
		float frac = (float)totalCount / (float)max(M, 1u);
		float4 c = (totalCount == M)
			? float4(0.92f, 0.78f + 0.12f * ((float)(accSum & 15u) / 15.0f), 0.20f + 0.40f * u, 1.0f)
			: float4(frac, 0.08f, 0.08f, 1.0f);
		gOut[px.y * w + px.x] = pack_rgba8(c);
	}
}

[shader("miss")]
void LoopMiss(inout LoopPayload p)
{
	p.color = float4(0.15f, 0.05f, 0.20f, 1.0f);
	p.count = 0u;
}

[shader("closesthit")]
void LoopCH_Nested(inout LoopPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	uint2 px = DispatchRaysIndex().xy;
	uint N = gParams.z;
	uint steps = 0u;
	uint acc = run_nested_80x80(N, px.x, px.y, steps);
	bool ok = (steps == N * N);
	p.color = ok
		? float4(0.20f + 0.55f * attr.barycentrics.x,
			 0.75f + 0.20f * ((float)(acc & 31u) / 31.0f),
			 0.30f + 0.50f * attr.barycentrics.y, 1.0f)
		: float4(0.90f, 0.05f, 0.05f, 1.0f);
	p.count = steps;
}

[shader("anyhit")]
void LoopAH_Nested(inout LoopPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	uint2 px = DispatchRaysIndex().xy;
	uint N = gParams.z;
	uint steps = 0u;
	uint acc = run_nested_80x80(N, px.x, px.y, steps);
	/* Depend directly on acc (not constant-foldable) so DXC keeps the 80x80 loop */
	uint pat = (((px.x >> 2) + (px.y >> 2)) + ((acc >> 8) & 1u)) & 1u;
	if (steps == N * N && pat != 0u)
		IgnoreHit();
}

[shader("closesthit")]
void LoopCH_Front(inout LoopPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	p.color = float4(0.15f, 0.82f, 0.25f + 0.30f * attr.barycentrics.x, 1.0f);
	p.count = 1u;
}

[shader("closesthit")]
void LoopCH_Back(inout LoopPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	p.color = float4(0.18f, 0.42f + 0.30f * attr.barycentrics.y, 0.92f, 1.0f);
	p.count = 2u;
}

[shader("closesthit")]
void LoopCH_Multi(inout LoopPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	uint2 px = DispatchRaysIndex().xy;
	uint seed = p.count;
	uint steps = 0u;
	uint acc = 0u;
	uint innerN = (gParams.z > 0u) ? 256u : 1u;
	[loop]
	for (uint i = 0u; i < innerN; i++) {
		acc += ((i * 5u + seed + px.x) & 7u);
		steps++;
	}
	p.count = steps;
	p.color = float4((float)(acc & 15u) / 15.0f, attr.barycentrics.x, attr.barycentrics.y, 1.0f);
}
