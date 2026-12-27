// SPDX-License-Identifier: MIT
//
// Hybrid deferred DXR passes (lib_6_3):
//   - HybridShadowRG: soft RT shadows reading raster G-buffer
//   - HybridReflRG:   RT reflections reading raster G-buffer
//   - HybridAoRG:     RT ambient occlusion (4 hemisphere rays) reading raster G-buffer
// Global root signature:
//   0: t0 TLAS (root SRV)
//   1: b0 HybridCB (root CBV)
//   2: descriptor table SRV t1..t3 (gGBufPos, gGBufNorm, gGBufAlb)
//   3: descriptor table UAV u0..u2 (gShadowOut, gReflOut, gAoOut)

RaytracingAccelerationStructure gScene : register(t0);
Texture2D<float4> gGBufPos : register(t1);
Texture2D<float4> gGBufNorm : register(t2);
Texture2D<float4> gGBufAlb : register(t3);

RWTexture2D<float> gShadowOut : register(u0);
RWTexture2D<float4> gReflOut : register(u1);
RWTexture2D<float> gAoOut : register(u2);

cbuffer HybridCB : register(b0)
{
	float4 gCamPos;
	float4 gLightPos;
	uint4 gDims; /* w, h, frameIdx, mode */
};

struct ReflPayload {
	float3 color;
	float hitT;
};

struct VisPayload {
	float vis;
};

static uint hash_u32(uint x)
{
	x ^= x >> 16;
	x *= 0x7feb352du;
	x ^= x >> 15;
	x *= 0x846ca68bu;
	x ^= x >> 16;
	return x;
}

static float hash_f(uint seed)
{
	return (float)(hash_u32(seed) & 0x00FFFFFFu) / 16777216.0f;
}

static void make_onb(float3 n, out float3 t, out float3 b)
{
	float3 up = abs(n.y) < 0.95f ? float3(0.0f, 1.0f, 0.0f) : float3(1.0f, 0.0f, 0.0f);
	t = normalize(cross(up, n));
	b = cross(n, t);
}

[shader("raygeneration")]
void HybridShadowRG()
{
	uint2 px = DispatchRaysIndex().xy;
	if (px.x >= gDims.x || px.y >= gDims.y)
		return;
	float4 nd = gGBufNorm.Load(int3(px, 0));
	if (dot(nd.xyz, nd.xyz) < 0.1f) {
		gShadowOut[px] = 1.0f;
		return;
	}
	float3 pos = gGBufPos.Load(int3(px, 0)).xyz;
	float3 n = normalize(nd.xyz);
	uint baseSeed = px.x * 1973u + px.y * 9277u + gDims.z * 26699u + 17u;

	float acc = 0.0f;
	for (uint s = 0u; s < 2u; s++) {
		float jx = (hash_f(baseSeed + s * 2u) - 0.5f) * 0.42f;
		float jz = (hash_f(baseSeed + s * 2u + 1u) - 0.5f) * 0.42f;
		float3 lpos = gLightPos.xyz + float3(jx, 0.0f, jz);
		float3 toL = lpos - pos;
		float dist = length(toL);
		float3 dir = toL / max(dist, 0.0001f);
		if (dot(n, dir) <= 0.0f)
			continue;

		RayDesc ray;
		ray.Origin = pos + n * 0.015f;
		ray.Direction = dir;
		ray.TMin = 0.002f;
		ray.TMax = max(dist - 0.03f, 0.01f);

		VisPayload vp;
		vp.vis = 0.0f;
		TraceRay(gScene,
			 RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER,
			 0xFFu, 0, 1, 1, ray, vp);
		acc += vp.vis;
	}
	gShadowOut[px] = acc * 0.5f;
}

[shader("raygeneration")]
void HybridReflRG()
{
	uint2 px = DispatchRaysIndex().xy;
	if (px.x >= gDims.x || px.y >= gDims.y)
		return;
	float4 nd = gGBufNorm.Load(int3(px, 0));
	if (dot(nd.xyz, nd.xyz) < 0.1f) {
		gReflOut[px] = float4(0.06f, 0.09f, 0.16f, 1.0f);
		return;
	}
	float3 pos = gGBufPos.Load(int3(px, 0)).xyz;
	float3 n = normalize(nd.xyz);
	float3 v = normalize(pos - gCamPos.xyz);
	float3 r = reflect(v, n);

	RayDesc ray;
	ray.Origin = pos + n * 0.015f;
	ray.Direction = r;
	ray.TMin = 0.002f;
	ray.TMax = 30.0f;

	ReflPayload rp;
	rp.color = float3(0.0f, 0.0f, 0.0f);
	rp.hitT = -1.0f;
	TraceRay(gScene, RAY_FLAG_NONE, 0xFFu, 0, 1, 0, ray, rp);
	gReflOut[px] = float4(rp.color, 1.0f);
}

[shader("raygeneration")]
void HybridAoRG()
{
	uint2 px = DispatchRaysIndex().xy;
	if (px.x >= gDims.x || px.y >= gDims.y)
		return;
	float4 nd = gGBufNorm.Load(int3(px, 0));
	if (dot(nd.xyz, nd.xyz) < 0.1f) {
		gAoOut[px] = 1.0f;
		return;
	}
	float3 pos = gGBufPos.Load(int3(px, 0)).xyz;
	float3 n = normalize(nd.xyz);
	float3 t, b;
	make_onb(n, t, b);

	uint baseSeed = px.x * 3571u + px.y * 7919u + gDims.z * 12997u + 101u;
	float acc = 0.0f;
	for (uint s = 0u; s < 4u; s++) {
		float u1 = hash_f(baseSeed + s * 2u);
		float u2 = hash_f(baseSeed + s * 2u + 1u);
		float phi = 6.2831853f * u1;
		float r = sqrt(u2);
		float x = r * cos(phi);
		float y = r * sin(phi);
		float z = sqrt(max(1.0f - u2, 0.02f));
		float3 dir = normalize(t * x + b * y + n * z);

		RayDesc ray;
		ray.Origin = pos + n * 0.015f;
		ray.Direction = dir;
		ray.TMin = 0.002f;
		ray.TMax = 1.8f;

		VisPayload vp;
		vp.vis = 0.0f;
		TraceRay(gScene,
			 RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER,
			 0xFFu, 0, 1, 1, ray, vp);
		acc += vp.vis;
	}
	gAoOut[px] = acc * 0.25f;
}

[shader("miss")]
void HybridMiss(inout ReflPayload p)
{
	float3 d = normalize(WorldRayDirection());
	float t = saturate(d.y * 0.5f + 0.5f);
	p.color = lerp(float3(0.08f, 0.10f, 0.15f), float3(0.25f, 0.42f, 0.72f), t);
	p.hitT = -1.0f;
}

[shader("miss")]
void HybridShadowMiss(inout VisPayload p)
{
	p.vis = 1.0f;
}

[shader("closesthit")]
void HybridReflCH(inout ReflPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	uint id = InstanceID();
	float3 base = float3(0.76f, 0.75f, 0.72f);
	if (id == 1u) base = float3(0.85f, 0.22f, 0.18f);      /* left red wall */
	else if (id == 2u) base = float3(0.18f, 0.78f, 0.28f); /* right green wall */
	else if (id == 3u) base = float3(0.90f, 0.72f, 0.22f); /* gold box */
	else if (id == 4u) base = float3(0.22f, 0.58f, 0.92f); /* cyan prism */
	else if (id >= 5u) base = float3(0.75f, 0.35f, 0.85f); /* extra streamed instances */

	float3 hitP = WorldRayOrigin() + WorldRayDirection() * RayTCurrent();
	float3 toL = normalize(gLightPos.xyz - hitP);
	float shade = 0.35f + 0.65f * saturate(abs(toL.y) * 0.8f + 0.2f * attr.barycentrics.x);
	p.color = base * shade;
	p.hitT = RayTCurrent();
}
