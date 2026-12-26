// SPDX-License-Identifier: MIT
//
// Recursion depth 1, 2 and 4 test library (lib_6_3):
// Two facing angled mirrors (InstanceID 0 left, InstanceID 1 right) plus a
// colorful back wall (InstanceID 2). Each mirror bounce increments depth
// and traces again while depth < min(gMaxDepth, 4).
//
//   MaxTraceRecursionDepth = 1: RayGen -> CH(depth=1), no bounce
//   MaxTraceRecursionDepth = 2: RayGen -> CH(1) -> CH/Miss(2)
//   MaxTraceRecursionDepth = 4: RayGen -> CH(1) -> CH(2) -> CH(3) -> CH/Miss(4)

RaytracingAccelerationStructure gScene : register(t0);
RWStructuredBuffer<uint> gOut : register(u0);

cbuffer RecParams : register(b0)
{
	uint gWidth;
	uint gHeight;
	uint gMaxDepth;
	uint gPad;
};

struct RecPayload {
	float3 color;
	uint depth;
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
void RayGenRec()
{
	uint2 px = DispatchRaysIndex().xy;
	uint2 dim = DispatchRaysDimensions().xy;
	if (px.x >= gWidth || px.y >= gHeight)
		return;

	float u = ((float)px.x + 0.5f) / (float)dim.x * 2.0f - 1.0f;
	float v = 1.0f - ((float)px.y + 0.5f) / (float)dim.y * 2.0f;

	RayDesc ray;
	ray.Origin = float3(0.0f, 0.0f, -2.0f);
	ray.Direction = normalize(float3(u * 1.1f, v * 0.7f, 1.0f));
	ray.TMin = 0.001f;
	ray.TMax = 100.0f;

	RecPayload p;
	p.color = float3(0.0f, 0.0f, 0.0f);
	p.depth = 1u;

	TraceRay(gScene, RAY_FLAG_NONE, 0xFFu, 0, 1, 0, ray, p);
	gOut[px.y * gWidth + px.x] = pack_rgba8(float4(p.color, 1.0f));
}

[shader("miss")]
void MissRec(inout RecPayload p)
{
	float d = (float)p.depth;
	p.color = float3(0.05f * d, 0.08f + 0.06f * d, 0.22f + 0.12f * d);
}

[shader("closesthit")]
void ClosestHitRec(inout RecPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	uint id = InstanceID();
	uint limit = min(gMaxDepth, 4u);

	if (id == 2u) {
		// Colorful target wall: color depends on barycentrics and bounce depth
		float2 b = attr.barycentrics;
		float w = saturate(1.0f - b.x - b.y);
		float boost = 0.45f + 0.18f * (float)p.depth;
		p.color = saturate(float3(0.2f + 0.8f * b.x, 0.2f + 0.8f * b.y, 0.2f + 0.8f * w) * boost);
		return;
	}

	// Parallel vertical mirrors: left at x=-0.80 (+X normal), right at x=+0.80 (-X normal)
	float3 normal = (id == 0u) ? float3(1.0f, 0.0f, 0.0f) : float3(-1.0f, 0.0f, 0.0f);
	float3 tint = (id == 0u) ? float3(0.95f, 0.35f, 0.25f) : float3(0.25f, 0.75f, 0.95f);

	if (p.depth >= limit) {
		p.color = tint * (0.45f + 0.12f * (float)p.depth);
		return;
	}

	float3 hitP = WorldRayOrigin() + WorldRayDirection() * RayTCurrent();
	float3 refl = reflect(normalize(WorldRayDirection()), normal);

	RayDesc nextRay;
	nextRay.Origin = hitP + normal * 0.002f;
	nextRay.Direction = normalize(refl);
	nextRay.TMin = 0.001f;
	nextRay.TMax = 100.0f;

	RecPayload sub;
	sub.color = float3(0.0f, 0.0f, 0.0f);
	sub.depth = p.depth + 1u;

	TraceRay(gScene, RAY_FLAG_NONE, 0xFFu, 0, 1, 0, nextRay, sub);
	p.color = 0.20f * tint + 0.80f * sub.color;
}
