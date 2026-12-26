// SPDX-License-Identifier: MIT
//
// Basic DXR 1.0 raytracing library (lib_6_3):
//   RayGenBasic, MissBasic, ClosestHitBasic
// Global root signature:
//   t0: TLAS (root SRV)
//   u0: RWStructuredBuffer<uint> RGBA8 output (root UAV)
//   b0: 4x uint32 root constants (width, height, mask, mode)

RaytracingAccelerationStructure gScene : register(t0);
RWStructuredBuffer<uint> gOut : register(u0);

cbuffer BasicParams : register(b0)
{
	uint gWidth;
	uint gHeight;
	uint gMask;
	uint gMode;
};

struct BasicPayload {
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
void RayGenBasic()
{
	uint2 px = DispatchRaysIndex().xy;
	uint2 dim = DispatchRaysDimensions().xy;
	if (px.x >= gWidth || px.y >= gHeight)
		return;

	float u = ((float)px.x + 0.5f) / (float)dim.x * 2.0f - 1.0f;
	float v = 1.0f - ((float)px.y + 0.5f) / (float)dim.y * 2.0f;

	RayDesc ray;
	ray.Origin = float3(u, v, -2.0f);
	ray.Direction = float3(0.0f, 0.0f, 1.0f);
	ray.TMin = 0.001f;
	ray.TMax = 100.0f;

	BasicPayload payload;
	payload.color = float4(0.0f, 0.0f, 0.0f, 1.0f);

	TraceRay(gScene, RAY_FLAG_NONE, gMask ? gMask : 0xFFu, 0, 1, 0, ray, payload);

	gOut[px.y * gWidth + px.x] = pack_rgba8(payload.color);
}

[shader("miss")]
void MissBasic(inout BasicPayload payload)
{
	uint2 px = DispatchRaysIndex().xy;
	uint2 dim = DispatchRaysDimensions().xy;
	float fy = ((float)px.y + 0.5f) / (float)dim.y;
	payload.color = float4(0.08f, 0.12f + 0.18f * fy, 0.25f + 0.20f * (1.0f - fy), 1.0f);
}

[shader("closesthit")]
void ClosestHitBasic(inout BasicPayload payload, in BuiltInTriangleIntersectionAttributes attr)
{
	float2 b = attr.barycentrics;
	float w = saturate(1.0f - b.x - b.y);
	payload.color = float4(b.x, b.y, w, 1.0f);
}
