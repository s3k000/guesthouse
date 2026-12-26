// SPDX-License-Identifier: MIT
//
// Feature DXR 1.0 shader library (lib_6_3):
//   - AnyHit alpha test (RayGenAnyHit, AnyHitAlpha, ClosestHitAnyHit, MissFeat)
//   - Procedural AABB + Intersection (RayGenAABB, IntersectSphere, ClosestHitAABB)
//   - Callable shaders (RayGenCallable, ClosestHitCallable, CallableStripe, CallableChecker)
//   - Local root signature per hit group (RayGenLocalRS, ClosestHitLocalRS)
//   - Instances: transforms, masks, InstanceID, hit group offsets (RayGenInstances, ClosestHitInst0/1/2)

RaytracingAccelerationStructure gScene : register(t0);
RWStructuredBuffer<uint> gOut : register(u0);

cbuffer FeatParams : register(b0)
{
	uint gWidth;
	uint gHeight;
	uint gMask;
	uint gMode;
};

cbuffer LocalHitParams : register(b0, space1)
{
	float4 gLocalTint;
};

struct FeatPayload {
	float4 color;
};

struct SphereAttr {
	float3 normal;
	uint sphereId;
};

struct CallParams {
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

static RayDesc make_ortho_ray(uint2 px, uint2 dim)
{
	float u = ((float)px.x + 0.5f) / (float)dim.x * 2.0f - 1.0f;
	float v = 1.0f - ((float)px.y + 0.5f) / (float)dim.y * 2.0f;
	RayDesc ray;
	ray.Origin = float3(u, v, -3.0f);
	ray.Direction = float3(0.0f, 0.0f, 1.0f);
	ray.TMin = 0.001f;
	ray.TMax = 100.0f;
	return ray;
}

// --- Shared RayGen / Miss for single-ray feature tests ---

[shader("raygeneration")]
void RayGenFeat()
{
	uint2 px = DispatchRaysIndex().xy;
	uint2 dim = DispatchRaysDimensions().xy;
	if (px.x >= gWidth || px.y >= gHeight)
		return;
	RayDesc ray = make_ortho_ray(px, dim);
	FeatPayload p;
	p.color = float4(0.0f, 0.0f, 0.0f, 1.0f);
	TraceRay(gScene, RAY_FLAG_NONE, gMask ? gMask : 0xFFu, 0, 1, 0, ray, p);
	gOut[px.y * gWidth + px.x] = pack_rgba8(p.color);
}

[shader("miss")]
void MissFeat(inout FeatPayload p)
{
	p.color = float4(0.08f, 0.10f, 0.16f, 1.0f);
}

// --- AnyHit with alpha cutout ---
// Front non-opaque quad (InstanceID == 0) has a circular hole + checkerboard cutout;
// opaque background triangle (InstanceID == 1) shows through ignored hits.

[shader("anyhit")]
void AnyHitAlpha(inout FeatPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	if (InstanceID() == 0u) {
		float3 hit = WorldRayOrigin() + WorldRayDirection() * RayTCurrent();
		// Circular cutout centered at origin (radius 0.35)
		float r2 = dot(hit.xy, hit.xy);
		if (r2 < 0.35f * 0.35f)
			IgnoreHit();
		// Checkerboard outside the circle
		int cx = (int)floor((hit.x + 2.0f) * 4.0f);
		int cy = (int)floor((hit.y + 2.0f) * 4.0f);
		if (((cx + cy) & 1) != 0)
			IgnoreHit();
	}
}

[shader("closesthit")]
void ClosestHitAnyHit(inout FeatPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	float2 b = attr.barycentrics;
	float w = saturate(1.0f - b.x - b.y);
	if (InstanceID() == 0u)
		p.color = float4(0.90f, 0.25f, 0.20f, 1.0f);
	else
		p.color = float4(0.15f + 0.5f * b.x, 0.70f + 0.25f * b.y, 0.25f + 0.6f * w, 1.0f);
}

// --- Procedural AABB + Intersection shader (2 spheres) ---

[shader("intersection")]
void IntersectSphere()
{
	uint pid = PrimitiveIndex();
	float3 center = (pid == 0u) ? float3(-0.38f, 0.05f, 0.0f) : float3(0.38f, -0.05f, 0.2f);
	float radius = (pid == 0u) ? 0.42f : 0.36f;

	float3 oc = ObjectRayOrigin() - center;
	float3 dir = ObjectRayDirection();
	float a = dot(dir, dir);
	float b = dot(oc, dir);
	float c = dot(oc, oc) - radius * radius;
	float disc = b * b - a * c;
	if (disc < 0.0f)
		return;

	float s = sqrt(disc);
	float t = (-b - s) / a;
	if (t < RayTMin() || t > RayTCurrent()) {
		t = (-b + s) / a;
		if (t < RayTMin() || t > RayTCurrent())
			return;
	}

	float3 hitP = ObjectRayOrigin() + dir * t;
	SphereAttr attr;
	attr.normal = normalize(hitP - center);
	attr.sphereId = pid;
	ReportHit(t, pid, attr);
}

[shader("closesthit")]
void ClosestHitAABB(inout FeatPayload p, in SphereAttr attr)
{
	float3 n = normalize(attr.normal);
	float3 lightDir = normalize(float3(0.4f, 0.7f, -0.6f));
	float ndl = saturate(dot(n, lightDir));
	float3 base = (attr.sphereId == 0u) ? float3(0.25f, 0.65f, 0.95f) : float3(0.95f, 0.55f, 0.20f);
	p.color = float4(base * (0.20f + 0.80f * ndl), 1.0f);
}

// --- Callable shaders ---

[shader("closesthit")]
void ClosestHitCallable(inout FeatPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	float2 b = attr.barycentrics;
	CallParams cp;
	cp.color = float4(b.x, b.y, saturate(1.0f - b.x - b.y), (float)PrimitiveIndex());
	uint idx = PrimitiveIndex() & 1u;
	CallShader(idx, cp);
	p.color = cp.color;
}

[shader("callable")]
void CallableStripe(inout CallParams cp)
{
	float stripe = (frac(cp.color.x * 6.0f) < 0.5f) ? 1.0f : 0.35f;
	cp.color = float4(0.95f * stripe, 0.25f * stripe, 0.30f + 0.5f * cp.color.y, 1.0f);
}

[shader("callable")]
void CallableChecker(inout CallParams cp)
{
	int cx = (int)floor(cp.color.x * 5.0f);
	int cy = (int)floor(cp.color.y * 5.0f);
	float v = (((cx + cy) & 1) == 0) ? 0.95f : 0.25f;
	cp.color = float4(0.20f, 0.90f * v, 0.95f * (1.0f - 0.5f * v), 1.0f);
}

// --- Local root signature per hit group ---

[shader("closesthit")]
void ClosestHitLocalRS(inout FeatPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	float2 b = attr.barycentrics;
	float shade = 0.55f + 0.45f * saturate(b.x + 0.5f * b.y);
	p.color = float4(gLocalTint.rgb * shade, 1.0f);
}

// --- Instances: transforms, masks, InstanceID, hit group offsets ---

[shader("closesthit")]
void ClosestHitInst0(inout FeatPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	float idScale = 0.4f + 0.6f * saturate((float)InstanceID() / 40.0f);
	p.color = float4(0.95f * idScale, 0.20f + 0.5f * attr.barycentrics.x, 0.20f, 1.0f);
}

[shader("closesthit")]
void ClosestHitInst1(inout FeatPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	float idScale = 0.4f + 0.6f * saturate((float)InstanceID() / 40.0f);
	p.color = float4(0.20f, 0.95f * idScale, 0.25f + 0.5f * attr.barycentrics.y, 1.0f);
}

[shader("closesthit")]
void ClosestHitInst2(inout FeatPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	float idScale = 0.4f + 0.6f * saturate((float)InstanceID() / 40.0f);
	p.color = float4(0.25f + 0.5f * attr.barycentrics.x, 0.30f, 0.95f * idScale, 1.0f);
}
