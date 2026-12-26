// SPDX-License-Identifier: MIT
//
// Benchmark DXR 1.0 shader library (lib_6_3) with three separate passes,
// each using MaxTraceRecursionDepth = 1 so primary, shadow and diffuse
// bounce GPU times are timed independently via GPU timestamps:
//   Pass 0 (BenchPrimaryRG): primary rays -> G-buffer (HitPosT, HitNormMat) + ambient
//   Pass 1 (BenchShadowRG):  shadow rays  -> adds direct lighting to gAccum
//   Pass 2 (BenchBounceRG):  1 diffuse bounce ray -> adds indirect lighting to gAccum

RaytracingAccelerationStructure gScene : register(t0);
ByteAddressBuffer gStaticVerts : register(t1);   // float3 positions (12 bytes each)
ByteAddressBuffer gStaticIdx : register(t2);     // uint32 indices (12 bytes per tri)

RWStructuredBuffer<float4> gHitPosT : register(u0);
RWStructuredBuffer<float4> gHitNormMat : register(u1);
RWStructuredBuffer<float4> gAccum : register(u2);

cbuffer BenchCB : register(b0)
{
	float4 gCamPos;
	float4 gCamRight;
	float4 gCamUp;
	float4 gCamFwd;
	float4 gLightPos;
	float4 gLightCol;
	float4 gDynOffset; // xyz = dynamic sphere center offset for animated refit
	uint gWidth;
	uint gHeight;
	uint gFrameIdx;
	uint gStaticTriCount;
};

struct PrimaryPayload {
	float4 posT;
	float4 normMat;
};

struct ShadowPayload {
	uint visible;
};

struct BouncePayload {
	float3 radiance;
	uint hit;
};

static uint wang_hash(uint s)
{
	s = (s ^ 61u) ^ (s >> 16u);
	s *= 9u;
	s = s ^ (s >> 4u);
	s *= 0x27d4eb2du;
	s = s ^ (s >> 15u);
	return s;
}

static float3 material_albedo(uint matId)
{
	if (matId == 1u) return float3(0.75f, 0.16f, 0.14f); // left red wall
	if (matId == 2u) return float3(0.16f, 0.65f, 0.18f); // right green wall
	if (matId == 3u) return float3(0.85f, 0.72f, 0.25f); // gold hero mesh
	if (matId == 4u) return float3(0.22f, 0.55f, 0.85f); // animated dynamic sphere
	return float3(0.74f, 0.74f, 0.72f);                  // neutral room walls/floor/ceiling
}

static float3 compute_tri_normal(uint instId, uint primIdx)
{
	if (instId == 0u && primIdx < gStaticTriCount) {
		uint3 idx = gStaticIdx.Load3(primIdx * 12u);
		float3 p0 = asfloat(gStaticVerts.Load3(idx.x * 12u));
		float3 p1 = asfloat(gStaticVerts.Load3(idx.y * 12u));
		float3 p2 = asfloat(gStaticVerts.Load3(idx.z * 12u));
		float3 n = cross(p1 - p0, p2 - p0);
		float len2 = dot(n, n);
		if (len2 > 1e-12f)
			return n * rsqrt(len2);
	}
	// Dynamic sphere (instId == 1): radial normal around animated center
	float3 hitP = WorldRayOrigin() + WorldRayDirection() * RayTCurrent();
	float3 rel = hitP - gDynOffset.xyz;
	float l2 = dot(rel, rel);
	return (l2 > 1e-10f) ? (rel * rsqrt(l2)) : float3(0.0f, 1.0f, 0.0f);
}

static uint classify_material(uint instId, uint primIdx, float3 hitP)
{
	if (instId == 1u)
		return 4u;
	// First 12 triangles are the Cornell box walls (2 tris per face)
	if (primIdx < 2u) return 1u;  // left wall
	if (primIdx < 4u) return 2u;  // right wall
	if (primIdx < 12u) return 0u; // back/floor/ceiling/front
	return 3u;                    // tessellated hero geometry
}

// --- Pass 0: Primary rays ---

[shader("raygeneration")]
void BenchPrimaryRG()
{
	uint2 px = DispatchRaysIndex().xy;
	if (px.x >= gWidth || px.y >= gHeight)
		return;
	uint idx = px.y * gWidth + px.x;

	float u = ((float)px.x + 0.5f) / (float)gWidth * 2.0f - 1.0f;
	float v = 1.0f - ((float)px.y + 0.5f) / (float)gHeight * 2.0f;

	RayDesc ray;
	ray.Origin = gCamPos.xyz;
	ray.Direction = normalize(gCamFwd.xyz + u * gCamRight.xyz + v * gCamUp.xyz);
	ray.TMin = 0.001f;
	ray.TMax = 100.0f;

	PrimaryPayload p;
	p.posT = float4(0.0f, 0.0f, 0.0f, -1.0f);
	p.normMat = float4(0.0f, 1.0f, 0.0f, 0.0f);

	TraceRay(gScene, RAY_FLAG_NONE, 0xFFu, 0, 1, 0, ray, p);

	gHitPosT[idx] = p.posT;
	gHitNormMat[idx] = p.normMat;
	if (p.posT.w > 0.0f) {
		float3 alb = material_albedo((uint)p.normMat.w);
		gAccum[idx] = float4(alb * 0.06f, 1.0f);
	} else {
		gAccum[idx] = float4(0.03f, 0.04f, 0.07f, 1.0f);
	}
}

[shader("miss")]
void BenchPrimaryMiss(inout PrimaryPayload p)
{
	p.posT = float4(0.0f, 0.0f, 0.0f, -1.0f);
	p.normMat = float4(0.0f, 1.0f, 0.0f, 0.0f);
}

[shader("closesthit")]
void BenchPrimaryCH(inout PrimaryPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	float t = RayTCurrent();
	float3 hitP = WorldRayOrigin() + WorldRayDirection() * t;
	float3 n = compute_tri_normal(InstanceID(), PrimitiveIndex());
	if (dot(n, WorldRayDirection()) > 0.0f)
		n = -n;
	uint matId = classify_material(InstanceID(), PrimitiveIndex(), hitP);
	p.posT = float4(hitP, t);
	p.normMat = float4(n, (float)matId);
}

// --- Pass 1: Shadow rays ---

[shader("raygeneration")]
void BenchShadowRG()
{
	uint2 px = DispatchRaysIndex().xy;
	if (px.x >= gWidth || px.y >= gHeight)
		return;
	uint idx = px.y * gWidth + px.x;

	float4 posT = gHitPosT[idx];
	if (posT.w <= 0.0f)
		return;

	float4 nm = gHitNormMat[idx];
	float3 n = nm.xyz;
	float3 toLight = gLightPos.xyz - posT.xyz;
	float dist2 = max(dot(toLight, toLight), 0.01f);
	float dist = sqrt(dist2);
	float3 ldir = toLight / dist;
	float ndl = saturate(dot(n, ldir));

	RayDesc ray;
	ray.Origin = posT.xyz + n * 0.002f;
	ray.Direction = ldir;
	ray.TMin = 0.001f;
	ray.TMax = max(dist - 0.004f, 0.002f);

	ShadowPayload sp;
	sp.visible = 0u;

	TraceRay(gScene,
		 RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_CLOSEST_HIT_SHADER,
		 0xFFu, 0, 1, 1, ray, sp);

	if (sp.visible != 0u && ndl > 0.0f) {
		float3 alb = material_albedo((uint)nm.w);
		float atten = 1.0f / (1.0f + 0.18f * dist2);
		float3 direct = alb * gLightCol.rgb * (ndl * atten);
		gAccum[idx] += float4(direct, 0.0f);
	}
}

[shader("miss")]
void BenchShadowMiss(inout ShadowPayload sp)
{
	sp.visible = 1u;
}

// --- Pass 2: One diffuse bounce ray ---

[shader("raygeneration")]
void BenchBounceRG()
{
	uint2 px = DispatchRaysIndex().xy;
	if (px.x >= gWidth || px.y >= gHeight)
		return;
	uint idx = px.y * gWidth + px.x;

	float4 posT = gHitPosT[idx];
	if (posT.w <= 0.0f)
		return;

	float4 nm = gHitNormMat[idx];
	float3 n = nm.xyz;

	// Deterministic cosine-weighted hemisphere sample
	uint h0 = wang_hash(idx ^ (gFrameIdx * 747796405u + 2891336453u));
	uint h1 = wang_hash(h0 + 17u);
	float u1 = (float)(h0 & 0xFFFFu) / 65536.0f;
	float u2 = (float)(h1 & 0xFFFFu) / 65536.0f;
	float r = sqrt(u1);
	float phi = 6.2831853f * u2;
	float3 localDir = float3(r * cos(phi), r * sin(phi), sqrt(max(0.0f, 1.0f - u1)));

	float3 up = (abs(n.y) < 0.9f) ? float3(0.0f, 1.0f, 0.0f) : float3(1.0f, 0.0f, 0.0f);
	float3 tangent = normalize(cross(up, n));
	float3 bitangent = cross(n, tangent);
	float3 bounceDir = normalize(tangent * localDir.x + bitangent * localDir.y + n * localDir.z);

	RayDesc ray;
	ray.Origin = posT.xyz + n * 0.002f;
	ray.Direction = bounceDir;
	ray.TMin = 0.001f;
	ray.TMax = 100.0f;

	BouncePayload bp;
	bp.radiance = float3(0.0f, 0.0f, 0.0f);
	bp.hit = 0u;

	TraceRay(gScene, RAY_FLAG_NONE, 0xFFu, 1, 1, 2, ray, bp);

	float3 alb = material_albedo((uint)nm.w);
	gAccum[idx] += float4(alb * bp.radiance * 0.65f, 0.0f);
}

[shader("miss")]
void BenchBounceMiss(inout BouncePayload bp)
{
	bp.radiance = float3(0.04f, 0.05f, 0.08f);
	bp.hit = 0u;
}

[shader("closesthit")]
void BenchBounceCH(inout BouncePayload bp, in BuiltInTriangleIntersectionAttributes attr)
{
	float t = RayTCurrent();
	float3 hitP = WorldRayOrigin() + WorldRayDirection() * t;
	float3 n = compute_tri_normal(InstanceID(), PrimitiveIndex());
	if (dot(n, WorldRayDirection()) > 0.0f)
		n = -n;
	uint matId = classify_material(InstanceID(), PrimitiveIndex(), hitP);
	float3 alb = material_albedo(matId);
	float3 toLight = gLightPos.xyz - hitP;
	float dist2 = max(dot(toLight, toLight), 0.01f);
	float ndl = saturate(dot(n, toLight * rsqrt(dist2)));
	float atten = 1.0f / (1.0f + 0.18f * dist2);
	bp.radiance = alb * (0.08f + gLightCol.rgb * (ndl * atten));
	bp.hit = 1u;
}
