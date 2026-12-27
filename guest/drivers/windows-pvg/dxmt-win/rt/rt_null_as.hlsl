// SPDX-License-Identifier: MIT
//
// Null acceleration structure tests (excluded from 'all' until driver fixes null-AS safety):
//   - NullAsRG/Miss/CH (lib_6_3): TraceRay against descriptor-table SRV with Location=0 -> Miss
//   - cs_rq_null (cs_6_5): RayQuery against descriptor-table SRV with Location=0 -> COMMITTED_NOTHING
// Root signature:
//   0: descriptor table SRV t0 (1 entry: RaytracingAccelerationStructure with Location=0)
//   1: u0 RWStructuredBuffer<uint> gOut (root UAV)
//   2: b0 NullCB (4 root 32-bit constants: w, h, 0, 0)

RaytracingAccelerationStructure gNullScene : register(t0);
RWStructuredBuffer<uint> gOut : register(u0);

cbuffer NullCB : register(b0)
{
	uint4 gParams;
};

struct NullPayload {
	float4 color;
	uint missed;
};

static uint pack_rgba8(float4 c)
{
	uint r = (uint)round(saturate(c.r) * 255.0f);
	uint g = (uint)round(saturate(c.g) * 255.0f);
	uint b = (uint)round(saturate(c.b) * 255.0f);
	uint a = (uint)round(saturate(c.a) * 255.0f);
	return r | (g << 8) | (b << 16) | (a << 24);
}

#ifndef NULL_AS_CS
[shader("raygeneration")]
void NullAsRG()
{
	uint2 px = DispatchRaysIndex().xy;
	uint w = gParams.x, h = gParams.y;
	if (px.x >= w || px.y >= h)
		return;
	RayDesc ray;
	ray.Origin = float3(0.0f, 0.0f, -1.0f);
	ray.Direction = float3(0.0f, 0.0f, 1.0f);
	ray.TMin = 0.001f;
	ray.TMax = 10.0f;
	NullPayload p;
	p.color = float4(1.0f, 0.0f, 0.0f, 1.0f);
	p.missed = 0u;
	TraceRay(gNullScene, RAY_FLAG_NONE, 0xFFu, 0, 1, 0, ray, p);
	gOut[px.y * w + px.x] = pack_rgba8(p.missed ? p.color : float4(1.0f, 0.0f, 0.0f, 1.0f));
}

[shader("miss")]
void NullAsMiss(inout NullPayload p)
{
	uint2 px = DispatchRaysIndex().xy;
	p.color = float4(0.15f, 0.65f + 0.20f * ((float)px.x / (float)max(gParams.x, 1u)), 0.35f, 1.0f);
	p.missed = 1u;
}

[shader("closesthit")]
void NullAsCH(inout NullPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	p.color = float4(1.0f, 0.0f, 1.0f, 1.0f);
	p.missed = 0u;
}
#else
[numthreads(8, 8, 1)]
void cs_rq_null(uint3 dtid : SV_DispatchThreadID)
{
	uint w = gParams.x, h = gParams.y;
	if (dtid.x >= w || dtid.y >= h)
		return;
	RayDesc ray;
	ray.Origin = float3(0.0f, 0.0f, -1.0f);
	ray.Direction = float3(0.0f, 0.0f, 1.0f);
	ray.TMin = 0.001f;
	ray.TMax = 10.0f;
	RayQuery<RAY_FLAG_FORCE_OPAQUE> q;
	q.TraceRayInline(gNullScene, RAY_FLAG_NONE, 0xFFu, ray);
	q.Proceed();
	bool ok = (q.CommittedStatus() == COMMITTED_NOTHING);
	gOut[dtid.y * w + dtid.x] = pack_rgba8(ok ? float4(0.20f, 0.45f, 0.85f, 1.0f)
						  : float4(1.0f, 0.0f, 0.0f, 1.0f));
}
#endif
