// SPDX-License-Identifier: MIT
//
// Game-stress DXR 1.0 shader library (lib_6_3) for d3d12rt:
//   - rt_many_hg:     ~200 hit group records with distinct local root constants
//   - rt_many_inst:   1000+ TLAS instances with distinct transforms & InstanceID
//   - rt_async_multi: multiple DispatchRays passes composited in one frame
//   - rt_big_payload: 80-byte payload preserved across recursion depth 4 + callable

RaytracingAccelerationStructure gScene : register(t0);
RWStructuredBuffer<uint> gOut : register(u0);

cbuffer StressCB : register(b0)
{
	uint gWidth;
	uint gHeight;
	uint gMask;
	uint gMode;
};

cbuffer MatLocalCB : register(b1)
{
	float4 gMatColor;
};

struct SmallPayload {
	float4 color;
	uint hit;
};

// 80-byte stack-heavy payload (5 x float4/uint4)
struct BigPayload {
	float4 accum;
	float4 w0;
	float4 w1;
	float4 w2;
	uint4 meta; // x=depth, y=maxDepth, z=checksum, w=flags
};

static uint pack_rgba8(float4 c)
{
	uint r = (uint)round(saturate(c.r) * 255.0f);
	uint g = (uint)round(saturate(c.g) * 255.0f);
	uint b = (uint)round(saturate(c.b) * 255.0f);
	uint a = (uint)round(saturate(c.a) * 255.0f);
	return r | (g << 8) | (b << 16) | (a << 24);
}

static float4 unpack_rgba8(uint u)
{
	return float4((float)(u & 0xFFu) / 255.0f,
		      (float)((u >> 8) & 0xFFu) / 255.0f,
		      (float)((u >> 16) & 0xFFu) / 255.0f,
		      (float)((u >> 24) & 0xFFu) / 255.0f);
}

// --- 1. Many hit groups (200 records with local root data) ---

[shader("raygeneration")]
void ManyHGRG()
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

	SmallPayload p;
	p.color = float4(0.04f, 0.04f, 0.06f, 1.0f);
	p.hit = 0u;

	TraceRay(gScene, RAY_FLAG_NONE, gMask, 0, 1, 0, ray, p);
	gOut[px.y * gWidth + px.x] = pack_rgba8(p.color);
}

[shader("miss")]
void ManyHGMiss(inout SmallPayload p)
{
	p.color = float4(0.04f, 0.04f, 0.06f, 1.0f);
	p.hit = 0u;
}

[shader("closesthit")]
void ManyHGCH_A(inout SmallPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	float shade = 0.78f + 0.22f * attr.barycentrics.x;
	p.color = float4(saturate(gMatColor.rgb * shade), 1.0f);
	p.hit = 1u;
}

[shader("closesthit")]
void ManyHGCH_B(inout SmallPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	float shade = 0.78f + 0.22f * attr.barycentrics.y;
	float3 inv = float3(1.0f, 1.0f, 1.0f) - gMatColor.rgb * 0.45f;
	p.color = float4(saturate(inv * shade), 1.0f);
	p.hit = 1u;
}

// --- 2. 1000+ TLAS instances ---

[shader("raygeneration")]
void ManyInstRG()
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

	SmallPayload p;
	p.color = float4(0.02f, 0.02f, 0.04f, 1.0f);
	p.hit = 0u;

	TraceRay(gScene, RAY_FLAG_NONE, gMask, 0, 1, 0, ray, p);
	gOut[px.y * gWidth + px.x] = pack_rgba8(p.color);
}

[shader("miss")]
void ManyInstMiss(inout SmallPayload p)
{
	p.color = float4(0.02f, 0.02f, 0.04f, 1.0f);
	p.hit = 0u;
}

[shader("closesthit")]
void ManyInstCH(inout SmallPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	uint id = InstanceID();
	// Unique reversible RGB encoding for 1024+ instances (32x32 grid)
	float r = (float)((id & 31u) * 8u + 4u) / 255.0f;
	float g = (float)(((id >> 5) & 31u) * 8u + 4u) / 255.0f;
	float b = (float)((((id * 11u) ^ (id >> 3)) & 31u) * 7u + 32u) / 255.0f;
	p.color = float4(r, g, b, 1.0f);
	p.hit = 1u;
}

// --- 3. Multi-dispatch + async compute AS build compositing ---

[shader("raygeneration")]
void MultiPassRG()
{
	uint2 px = DispatchRaysIndex().xy;
	if (px.x >= gWidth || px.y >= gHeight)
		return;
	uint idx = px.y * gWidth + px.x;
	float u = ((float)px.x + 0.5f) / (float)gWidth * 2.0f - 1.0f;
	float v = 1.0f - ((float)px.y + 0.5f) / (float)gHeight * 2.0f;

	// Mode 0: write base layer (TLAS A); Mode 1: overlay async TLAS B; Mode 2: shifted rim pass (TLAS A)
	float shiftX = (gMode == 2u) ? 0.18f : 0.0f;
	float shiftY = (gMode == 2u) ? -0.14f : 0.0f;

	RayDesc ray;
	ray.Origin = float3(u + shiftX, v + shiftY, -1.0f);
	ray.Direction = float3(0.0f, 0.0f, 1.0f);
	ray.TMin = 0.001f;
	ray.TMax = 10.0f;

	SmallPayload p;
	p.color = float4(0.0f, 0.0f, 0.0f, 0.0f);
	p.hit = 0u;

	TraceRay(gScene, RAY_FLAG_NONE, gMask, 0, 1, 0, ray, p);

	if (gMode == 0u) {
		float4 baseCol = p.hit != 0u ? p.color : float4(0.06f, 0.08f, 0.14f, 1.0f);
		gOut[idx] = pack_rgba8(baseCol);
	} else if (gMode == 1u) {
		if (p.hit != 0u) {
			float4 prev = unpack_rgba8(gOut[idx]);
			float4 mixc = float4(lerp(prev.rgb, p.color.rgb, 0.75f), 1.0f);
			gOut[idx] = pack_rgba8(mixc);
		}
	} else {
		if (p.hit != 0u) {
			float4 prev = unpack_rgba8(gOut[idx]);
			float4 mixc = float4(saturate(prev.rgb + p.color.rgb * 0.35f), 1.0f);
			gOut[idx] = pack_rgba8(mixc);
		}
	}
}

[shader("miss")]
void MultiPassMiss(inout SmallPayload p)
{
	p.hit = 0u;
}

[shader("closesthit")]
void MultiPassCH(inout SmallPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	uint id = InstanceID();
	float3 c = float3(0.85f, 0.25f, 0.20f);
	if (id == 1u)
		c = float3(0.20f, 0.85f, 0.35f);
	else if (id == 2u)
		c = float3(0.25f, 0.55f, 0.95f);
	p.color = float4(c * (0.7f + 0.3f * attr.barycentrics.x), 1.0f);
	p.hit = 1u;
}

// --- 4. Stack-heavy 80-byte payload across callable + recursion depth 4 ---

[shader("callable")]
void BigPayloadCall(inout BigPayload p)
{
	// Mutate deep fields of the 80-byte payload and update checksum
	p.w2 = float4(p.w0.x + 0.25f, p.w1.y + 0.125f, 0.5f, 1.0f);
	p.meta.z ^= 0x13572468u;
	p.meta.w |= 1u;
}

[shader("raygeneration")]
void BigPayloadRG()
{
	uint2 px = DispatchRaysIndex().xy;
	if (px.x >= gWidth || px.y >= gHeight)
		return;
	float u = ((float)px.x + 0.5f) / (float)gWidth * 2.0f - 1.0f;
	float v = 1.0f - ((float)px.y + 0.5f) / (float)gHeight * 2.0f;

	uint seed = (px.y * 131u + px.x * 17u) ^ 0x5A3C9E11u;

	BigPayload p;
	p.accum = float4(0.0f, 0.0f, 0.0f, 1.0f);
	p.w0 = float4(0.5f + 0.25f * u, 0.5f + 0.25f * v, 0.375f, 0.75f);
	p.w1 = float4(0.625f, 0.25f, 0.875f, 0.5f);
	p.w2 = float4(0.0f, 0.0f, 0.0f, 0.0f);
	p.meta = uint4(0u, gMode > 0u ? min(gMode, 4u) : 4u, seed, 0u);

	CallShader(0u, p);

	float4 expectW2 = float4(p.w0.x + 0.25f, p.w1.y + 0.125f, 0.5f, 1.0f);
	uint expectSeed = seed ^ 0x13572468u;

	RayDesc ray;
	ray.Origin = float3(u, v, -1.0f);
	ray.Direction = float3(0.0f, 0.0f, 1.0f);
	ray.TMin = 0.001f;
	ray.TMax = 20.0f;

	TraceRay(gScene, RAY_FLAG_NONE, gMask, 0, 1, 0, ray, p);

	// Verify tail fields (w1, w2, meta) survived callable + up to 4 recursion levels intact
	float err = abs(p.w2.x - expectW2.x) + abs(p.w2.y - expectW2.y) +
		    abs(p.w2.z - expectW2.z) + abs(p.w1.z - 0.875f);
	bool ok = (err < 0.01f) && ((p.meta.w & 1u) != 0u) && (p.meta.z == expectSeed);

	if (!ok) {
		// Bright magenta signals 80-byte payload corruption
		gOut[px.y * gWidth + px.x] = pack_rgba8(float4(1.0f, 0.0f, 1.0f, 1.0f));
	} else {
		gOut[px.y * gWidth + px.x] = pack_rgba8(float4(saturate(p.accum.rgb), 1.0f));
	}
}

[shader("miss")]
void BigPayloadMiss(inout BigPayload p)
{
	float scale = (p.meta.x == 0u) ? 1.0f : 0.25f;
	p.accum.rgb += float3(0.08f, 0.12f, 0.24f) * scale;
}

[shader("closesthit")]
void BigPayloadCH(inout BigPayload p, in BuiltInTriangleIntersectionAttributes attr)
{
	uint d = p.meta.x;
	uint id = InstanceID();
	float3 base = float3(0.75f, 0.22f, 0.18f);
	if (id == 1u) base = float3(0.20f, 0.72f, 0.28f);
	else if (id == 2u) base = float3(0.22f, 0.42f, 0.82f);
	else if (id == 3u) base = float3(0.82f, 0.72f, 0.20f);

	// Keep local copies on shader stack across nested TraceRay
	float4 savedW0 = p.w0;
	float4 savedW1 = p.w1;
	float4 savedW2 = p.w2;
	uint savedCs = p.meta.z;

	float atten = (d == 0u) ? 0.55f : ((d == 1u) ? 0.30f : ((d == 2u) ? 0.20f : 0.15f));
	p.accum.rgb += base * atten * (0.75f + 0.25f * savedW2.z);

	if (d + 1u < p.meta.y && d < 3u) {
		float3 hitP = WorldRayOrigin() + WorldRayDirection() * RayTCurrent();
		// Bounce toward next plane with slight lateral offset so every depth hits a distinct layer
		RayDesc nextRay;
		nextRay.Origin = hitP + float3(0.06f, -0.04f, 0.01f);
		nextRay.Direction = normalize(float3(0.08f, -0.05f, 1.0f));
		nextRay.TMin = 0.001f;
		nextRay.TMax = 20.0f;

		BigPayload sub = p;
		sub.meta.x = d + 1u;
		sub.meta.z = savedCs ^ (0x9E3779B9u * (d + 1u));
		TraceRay(gScene, RAY_FLAG_NONE, gMask, 0, 1, 0, nextRay, sub);

		// Verify child call did not corrupt our local stack or its own tail fields
		uint expectSubCs = savedCs ^ (0x9E3779B9u * (d + 1u));
		if (sub.meta.z != expectSubCs || abs(sub.w2.z - savedW2.z) > 0.01f)
			p.meta.z = 0xBAD00000u;
		else
			p.accum.rgb = sub.accum.rgb;
		p.w0 = savedW0;
		p.w1 = savedW1;
		p.w2 = savedW2;
	}
}
