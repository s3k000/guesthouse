// SPDX-License-Identifier: MIT
//
// Inline RayQuery shaders (SM 6.5) for d3d12rt:
//   cs_rq_root  - 64x64 CS RayQuery with root SRV (t0) and root UAV buffer (u0)
//   cs_rq_table - 64x64 CS RayQuery with descriptor-table SRV (t0) and RWTexture2D (u0)
//   vs_rq_fs    - fullscreen triangle VS for PS RayQuery
//   ps_rq_root  - 64x64 PS RayQuery with root SRV (t0) outputting to RTV0

RaytracingAccelerationStructure gScene : register(t0);

cbuffer RqParams : register(b0)
{
	uint gWidth;
	uint gHeight;
	uint gMask;
	uint gMode;
};

static uint pack_rgba8(float4 c)
{
	uint r = (uint)round(saturate(c.r) * 255.0f);
	uint g = (uint)round(saturate(c.g) * 255.0f);
	uint b = (uint)round(saturate(c.b) * 255.0f);
	uint a = (uint)round(saturate(c.a) * 255.0f);
	return r | (g << 8) | (b << 16) | (a << 24);
}

static float4 trace_inline_pixel(uint2 px)
{
	float u = ((float)px.x + 0.5f) / (float)gWidth * 2.0f - 1.0f;
	float v = 1.0f - ((float)px.y + 0.5f) / (float)gHeight * 2.0f;

	RayDesc ray;
	ray.Origin = float3(u, v, -2.0f);
	ray.Direction = float3(0.0f, 0.0f, 1.0f);
	ray.TMin = 0.001f;
	ray.TMax = 100.0f;

	RayQuery<RAY_FLAG_NONE> q;
	q.TraceRayInline(gScene, RAY_FLAG_NONE, gMask ? gMask : 0xFFu, ray);

	[loop]
	for (uint iter = 0; iter < 16u; ++iter) {
		if (!q.Proceed())
			break;
		if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE)
			q.CommitNonOpaqueTriangleHit();
	}

	if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
		float2 b = q.CommittedTriangleBarycentrics();
		float w = saturate(1.0f - b.x - b.y);
		if (gMode == 1u) {
			// Highlight instance/primitive for update/compaction/format checks
			return float4(0.15f + 0.85f * b.x, 0.15f + 0.85f * b.y, 0.15f + 0.85f * w, 1.0f);
		}
		return float4(b.x, b.y, w, 1.0f);
	}
	return float4(0.10f, 0.15f, 0.25f, 1.0f);
}

#ifndef RQ_TABLE
RWStructuredBuffer<uint> gOutBuf : register(u0);

[numthreads(8, 8, 1)]
void cs_rq_root(uint3 tid : SV_DispatchThreadID)
{
	if (tid.x >= gWidth || tid.y >= gHeight)
		return;
	float4 col = trace_inline_pixel(tid.xy);
	gOutBuf[tid.y * gWidth + tid.x] = pack_rgba8(col);
}
#else
RWTexture2D<float4> gOutTex : register(u0);

[numthreads(8, 8, 1)]
void cs_rq_table(uint3 tid : SV_DispatchThreadID)
{
	if (tid.x >= gWidth || tid.y >= gHeight)
		return;
	gOutTex[tid.xy] = trace_inline_pixel(tid.xy);
}
#endif

struct VsOut {
	float4 pos : SV_Position;
};

VsOut vs_rq_fs(uint vid : SV_VertexID)
{
	VsOut o;
	float2 p = float2((vid == 1u) ? 3.0f : -1.0f, (vid == 2u) ? 3.0f : -1.0f);
	o.pos = float4(p, 0.0f, 1.0f);
	return o;
}

float4 ps_rq_root(VsOut inp) : SV_Target0
{
	uint2 px = uint2((uint)inp.pos.x, (uint)inp.pos.y);
	if (px.x >= gWidth || px.y >= gHeight)
		return float4(0.0f, 0.0f, 0.0f, 1.0f);
	return trace_inline_pixel(px);
}
