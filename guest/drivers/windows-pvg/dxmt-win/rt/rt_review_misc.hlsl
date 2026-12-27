// SPDX-License-Identifier: MIT
//
// Review-driven DXR test library (lib_6_3) covering:
//   - Case 3 (rt_call_nested): 2-level nested CallShader inside callable shaders
//   - Case 6 (rt_alias_mtq):   Aliasing-barrier-separated DispatchRays read/write
//   - Case 7 (rt_many_hg_scale): 4 TraceRay sites + compact CH for 300/1000 hit groups
//   - Case 8 (rt_indirect_nested): 2-stage GPU-counted nested ExecuteIndirect(DispatchRays)
// Global root signature:
//   0: t0 TLAS (root SRV)
//   1: u0 RWStructuredBuffer<uint> gOut (root UAV)
//   2: b0 ReviewCB (4 root 32-bit constants)
//   3: t1 StructuredBuffer<uint> gInBuf (root SRV)

RaytracingAccelerationStructure gScene : register(t0);
RWStructuredBuffer<uint> gOut : register(u0);
StructuredBuffer<uint> gInBuf : register(t1);

cbuffer ReviewCB : register(b0)
{
	uint4 gParams; /* x=w, y=h, z=mask/extra, w=mode */
};

cbuffer ReviewLocalCB : register(b1)
{
	float4 gLocalData;
};

struct ReviewPayload {
	float4 color;
	uint depth;
};

struct CallNestParams {
	float3 color;
	uint depth;
	uint2 px;
};

static uint pack_rgba8(float4 c)
{
	uint r = (uint)round(saturate(c.r) * 255.0f);
	uint g = (uint)round(saturate(c.g) * 255.0f);
	uint b = (uint)round(saturate(c.b) * 255.0f);
	uint a = (uint)round(saturate(c.a) * 255.0f);
	return r | (g << 8) | (b << 16) | (a << 24);
}

static float4 unpack_rgba8(uint p)
{
	return float4((float)(p & 255u), (float)((p >> 8) & 255u),
		      (float)((p >> 16) & 255u), (float)((p >> 24) & 255u)) / 255.0f;
}

/* ==================== Case 3: Nested CallShader (2 levels) ==================== */
[shader("raygeneration")]
void CallNestRG()
{
	uint2 px = DispatchRaysIndex().xy;
	uint w = gParams.x, h = gParams.y;
	if (px.x >= w || px.y >= h)
		return;
	uint hw = w >> 1, hh = h >> 1;

	if (px.y < hh) {
		/* Top half: RayGen -> CallL1_{A,B} -> CallL2_{A,B} */
		CallNestParams cp;
		cp.color = float3(0.10f, 0.10f, 0.10f);
		cp.depth = 0u;
		cp.px = px;
		uint idx = (px.x < hw) ? 0u : 1u;
		CallShader(idx, cp);
		float3 col = (cp.depth == 2u) ? cp.color : float3(1.0f, 0.0f, 0.0f);
		gOut[px.y * w + px.x] = pack_rgba8(float4(col, 1.0f));
	} else {
		/* Bottom half: RayGen -> TraceRay -> ClosestHit -> CallL1_{A,B} -> CallL2_{A,B} */
		float u = (((float)px.x + 0.5f) / (float)w) * 2.0f - 1.0f;
		float v = 1.0f - (((float)(px.y - hh) + 0.5f) / (float)hh) * 2.0f;
		RayDesc ray;
		ray.Origin = float3(u, v, -1.0f);
		ray.Direction = float3(0.0f, 0.0f, 1.0f);
		ray.TMin = 0.001f;
		ray.TMax = 10.0f;
		ReviewPayload rp;
		rp.color = float4(0.0f, 0.0f, 0.0f, 1.0f);
		rp.depth = 0u;
		TraceRay(gScene, RAY_FLAG_NONE, 0xFFu, 0, 1, 0, ray, rp);
		gOut[px.y * w + px.x] = pack_rgba8(rp.color);
	}
}

[shader("miss")]
void CallNestMiss(inout ReviewPayload p)
{
	p.color = float4(0.08f, 0.10f, 0.16f, 1.0f);
}

[shader("closesthit")]
void CallNestCH(inout ReviewPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	uint2 px = DispatchRaysIndex().xy;
	uint hw = gParams.x >> 1;
	CallNestParams cp;
	cp.color = float3(attr.barycentrics.x * 0.25f, attr.barycentrics.y * 0.25f, 0.15f);
	cp.depth = 0u;
	cp.px = px;
	uint idx = (px.x < hw) ? 0u : 1u;
	CallShader(idx, cp);
	p.color = (cp.depth == 2u) ? float4(cp.color, 1.0f) : float4(1.0f, 0.0f, 0.0f, 1.0f);
	p.depth = cp.depth;
}

[shader("callable")]
void CallL1_A(inout CallNestParams cp)
{
	cp.color += float3(0.35f, 0.08f, 0.05f);
	cp.depth += 1u;
	CallShader(2u, cp);
}

[shader("callable")]
void CallL1_B(inout CallNestParams cp)
{
	cp.color += float3(0.05f, 0.35f, 0.12f);
	cp.depth += 1u;
	CallShader(3u, cp);
}

[shader("callable")]
void CallL2_A(inout CallNestParams cp)
{
	uint stripe = ((cp.px.x + cp.px.y) >> 2) & 1u;
	cp.color += stripe ? float3(0.15f, 0.15f, 0.55f) : float3(0.35f, 0.30f, 0.10f);
	cp.depth += 1u;
}

[shader("callable")]
void CallL2_B(inout CallNestParams cp)
{
	uint stripe = ((cp.px.x ^ cp.px.y) >> 2) & 1u;
	cp.color += stripe ? float3(0.45f, 0.25f, 0.08f) : float3(0.10f, 0.25f, 0.55f);
	cp.depth += 1u;
}

/* ==================== Case 6: Aliasing-barrier DispatchRays ==================== */
[shader("raygeneration")]
void AliasWriteRG()
{
	uint2 px = DispatchRaysIndex().xy;
	uint w = gParams.x, h = gParams.y;
	if (px.x >= w || px.y >= h)
		return;
	float u = (((float)px.x + 0.5f) / (float)w) * 2.0f - 1.0f;
	float v = 1.0f - (((float)px.y + 0.5f) / (float)h) * 2.0f;
	RayDesc ray;
	ray.Origin = float3(u, v, -1.0f);
	ray.Direction = float3(0.0f, 0.0f, 1.0f);
	ray.TMin = 0.001f;
	ray.TMax = 10.0f;
	ReviewPayload rp;
	rp.color = float4(0.0f, 0.0f, 0.0f, 1.0f);
	rp.depth = gParams.w; /* iteration stamp */
	TraceRay(gScene, RAY_FLAG_NONE, 0xFFu, 0, 1, 0, ray, rp);
	gOut[px.y * w + px.x] = pack_rgba8(rp.color);
}

[shader("raygeneration")]
void AliasReadRG()
{
	uint2 px = DispatchRaysIndex().xy;
	uint w = gParams.x, h = gParams.y;
	if (px.x >= w || px.y >= h)
		return;
	/* Read value written by AliasWriteRG through aliased buffer gInBuf (t1) */
	float4 prev = unpack_rgba8(gInBuf[px.y * w + px.x]);
	float u = (((float)px.x + 0.5f) / (float)w) * 2.0f - 1.0f;
	float v = 1.0f - (((float)px.y + 0.5f) / (float)h) * 2.0f;
	RayDesc ray;
	ray.Origin = float3(u, v, -1.0f);
	ray.Direction = float3(0.0f, 0.0f, 1.0f);
	ray.TMin = 0.001f;
	ray.TMax = 10.0f;
	ReviewPayload rp;
	rp.color = float4(0.0f, 0.0f, 0.0f, 1.0f);
	rp.depth = gParams.w;
	TraceRay(gScene, RAY_FLAG_NONE, 0xFFu, 0, 1, 0, ray, rp);
	float3 mixed = saturate(prev.rgb * 0.65f + rp.color.bgr * 0.35f);
	gOut[px.y * w + px.x] = pack_rgba8(float4(mixed, 1.0f));
}

[shader("miss")]
void AliasMiss(inout ReviewPayload p)
{
	float t = (float)(p.depth & 7u) / 16.0f;
	p.color = float4(0.12f + t, 0.18f, 0.34f + t, 1.0f);
}

[shader("closesthit")]
void AliasCH(inout ReviewPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	float s = 0.08f * (float)(p.depth & 3u);
	p.color = float4(saturate(0.35f + 0.50f * attr.barycentrics.x + s),
			 saturate(0.25f + 0.55f * attr.barycentrics.y),
			 saturate(0.20f + 0.40f * (float)(PrimitiveIndex() & 3u) / 3.0f), 1.0f);
}

/* ==================== Case 7: 300 / 1000 Hit Groups x 4 TraceRay sites ==================== */
[shader("raygeneration")]
void ScaleRG()
{
	uint2 px = DispatchRaysIndex().xy;
	uint w = gParams.x, h = gParams.y;
	if (px.x >= w || px.y >= h)
		return;
	float u = (((float)px.x + 0.5f) / (float)w) * 2.0f - 1.0f;
	float v = 1.0f - (((float)px.y + 0.5f) / (float)h) * 2.0f;

	RayDesc ray;
	ray.Origin = float3(u, v, -1.0f);
	ray.Direction = float3(0.0f, 0.0f, 1.0f);
	ray.TMin = 0.001f;
	ray.TMax = 10.0f;

	ReviewPayload rp;
	rp.color = float4(0.0f, 0.0f, 0.0f, 1.0f);
	rp.depth = 0u;

	/* 4 distinct TraceRay call sites (one per quadrant) to exercise multi-site pipeline scaling */
	uint q = (px.x >= (w >> 1) ? 1u : 0u) + (px.y >= (h >> 1) ? 2u : 0u);
	if (q == 0u) {
		TraceRay(gScene, RAY_FLAG_NONE, 0xFFu, 0, 1, 0, ray, rp);
	} else if (q == 1u) {
		TraceRay(gScene, RAY_FLAG_CULL_FRONT_FACING_TRIANGLES, 0xFFu, 0, 1, 0, ray, rp);
	} else if (q == 2u) {
		TraceRay(gScene, RAY_FLAG_FORCE_OPAQUE, 0xFFu, 0, 1, 0, ray, rp);
	} else {
		TraceRay(gScene, RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES, 0xFFu, 0, 1, 0, ray, rp);
	}
	gOut[px.y * w + px.x] = pack_rgba8(rp.color);
}

[shader("miss")]
void ScaleMiss(inout ReviewPayload p)
{
	p.color = float4(0.06f, 0.07f, 0.11f, 1.0f);
}

[shader("closesthit")]
void ScaleCH(inout ReviewPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	p.color = float4(saturate(gLocalData.rgb * (0.72f + 0.28f * attr.barycentrics.x)), 1.0f);
}

/* ==================== Case 8: Nested GPU-counted ExecuteIndirect ==================== */
static void ind_stage1_common(uint yOff, float3 tint)
{
	uint2 d = DispatchRaysIndex().xy;
	uint w = gParams.x, h = gParams.y;
	uint2 px = uint2(d.x, d.y + yOff);
	if (px.x >= w || px.y >= h)
		return;
	float u = (((float)px.x + 0.5f) / (float)w) * 2.0f - 1.0f;
	float v = 1.0f - (((float)px.y + 0.5f) / (float)h) * 2.0f;
	RayDesc ray;
	ray.Origin = float3(u, v, -1.0f);
	ray.Direction = float3(0.0f, 0.0f, 1.0f);
	ray.TMin = 0.001f;
	ray.TMax = 10.0f;
	ReviewPayload rp;
	rp.color = float4(0.0f, 0.0f, 0.0f, 1.0f);
	rp.depth = 0u;
	TraceRay(gScene, RAY_FLAG_NONE, 0xFFu, 0, 1, 0, ray, rp);
	gOut[px.y * w + px.x] = pack_rgba8(float4(saturate(rp.color.rgb * tint), rp.depth > 0u ? 1.0f : 0.0f));
}

[shader("raygeneration")]
void IndStage1RG_Top() { ind_stage1_common(0u, float3(1.0f, 0.85f, 0.70f)); }

[shader("raygeneration")]
void IndStage1RG_Bot() { ind_stage1_common(gParams.y >> 1, float3(0.70f, 0.90f, 1.0f)); }

[shader("raygeneration")]
void IndStage1RG_Poison()
{
	uint2 px = DispatchRaysIndex().xy;
	if (px.x < gParams.x && px.y < gParams.y)
		gOut[px.y * gParams.x + px.x] = pack_rgba8(float4(1.0f, 0.0f, 1.0f, 1.0f));
}

static void ind_stage2_tile(uint ox, uint oy, float3 accent)
{
	uint2 d = DispatchRaysIndex().xy;
	uint w = gParams.x, h = gParams.y;
	uint2 px = uint2(ox + d.x, oy + d.y);
	if (px.x >= w || px.y >= h)
		return;
	float4 s1 = unpack_rgba8(gInBuf[px.y * w + px.x]);
	float u = (((float)px.x + 0.5f) / (float)w) * 2.0f - 1.0f;
	float v = 1.0f - (((float)px.y + 0.5f) / (float)h) * 2.0f;
	RayDesc ray;
	ray.Origin = float3(u, v, -1.0f);
	ray.Direction = float3(0.0f, 0.0f, 1.0f);
	ray.TMin = 0.001f;
	ray.TMax = 10.0f;
	ReviewPayload rp;
	rp.color = float4(0.0f, 0.0f, 0.0f, 1.0f);
	rp.depth = 0u;
	TraceRay(gScene, RAY_FLAG_NONE, 0xFFu, 0, 1, 0, ray, rp);
	float3 c = saturate(s1.rgb * 0.55f + rp.color.rgb * accent * 0.45f);
	gOut[px.y * w + px.x] = pack_rgba8(float4(c, 1.0f));
}

[shader("raygeneration")]
void IndStage2RG_Q0() { ind_stage2_tile(0u, 0u, float3(1.0f, 0.45f, 0.35f)); }

[shader("raygeneration")]
void IndStage2RG_Q1() { ind_stage2_tile(gParams.x >> 1, 0u, float3(0.35f, 1.0f, 0.45f)); }

[shader("raygeneration")]
void IndStage2RG_Q2() { ind_stage2_tile(0u, gParams.y >> 1, float3(0.35f, 0.55f, 1.0f)); }

[shader("raygeneration")]
void IndStage2RG_Q3() { ind_stage2_tile(gParams.x >> 1, gParams.y >> 1, float3(1.0f, 0.88f, 0.30f)); }

[shader("raygeneration")]
void IndStage2RG_Poison()
{
	uint2 px = DispatchRaysIndex().xy;
	if (px.x < gParams.x && px.y < gParams.y)
		gOut[px.y * gParams.x + px.x] = pack_rgba8(float4(1.0f, 0.0f, 0.0f, 1.0f));
}

[shader("miss")]
void IndMiss(inout ReviewPayload p)
{
	p.color = float4(0.08f, 0.12f, 0.22f, 1.0f);
	p.depth = 0u;
}

[shader("closesthit")]
void IndCH(inout ReviewPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	uint id = InstanceID();
	float3 base = (id == 0u) ? float3(0.85f, 0.32f, 0.24f)
		    : (id == 1u) ? float3(0.24f, 0.82f, 0.36f)
		    : (id == 2u) ? float3(0.26f, 0.52f, 0.90f)
				 : float3(0.92f, 0.76f, 0.24f);
	p.color = float4(base * (0.65f + 0.35f * attr.barycentrics.x), 1.0f);
	p.depth = 1u;
}
