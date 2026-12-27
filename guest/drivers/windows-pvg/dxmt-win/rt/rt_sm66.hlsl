// SPDX-License-Identifier: MIT
//
// Real Shader Model 6.6 DXR library (lib_6_6) exercising:
//   - ResourceDescriptorHeap[] dynamic indexing (Texture2D SRV, uint64_t SRV, RWStructuredBuffer UAV)
//   - 64-bit integer arithmetic (uint64_t)
//   - Wave operations in raygen (wave-width invariant across 4-wide WARP and 32-wide Apple GPU)
//   - Local root signature constants (b1) inside lib_6_6 hit group
// Linked in the same RTPSO alongside rt_sm65.hlsl (lib_6_5) and rt_basic.hlsl (lib_6_3).
// Global root signature (with CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED):
//   0: t0 TLAS (root SRV)
//   1: u0 RWStructuredBuffer<uint> gFallbackOut (root UAV, shared compatibility with lib_6_3)
//   2: b0 Sm66CB (8 root 32-bit constants)

RaytracingAccelerationStructure gScene : register(t0);

cbuffer Sm66CB : register(b0)
{
	uint gW;
	uint gH;
	uint gMask;
	uint gMode;
	uint gTexIdx;
	uint gBufIdx;
	uint gUavIdx;
	uint gPad;
};

cbuffer Sm66LocalCB : register(b1)
{
	float4 gLocalCol;
};

struct Sm66Payload {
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
void RayGenSm66()
{
	uint2 px = DispatchRaysIndex().xy;
	if (px.x >= gW || px.y >= gH)
		return;

	/* Wave operations in raygen (width-invariant identities for 4-wide WARP & 32-wide Apple GPU) */
	uint wSize = WaveGetLaneCount();
	uint wLane = WaveGetLaneIndex();
	uint wSum = WaveActiveSum(1u);
	uint wCnt = WaveActiveCountBits(true);
	uint wPref = WavePrefixCountBits(true);
	uint wMin = WaveActiveMin(17u);
	uint wMax = WaveActiveMax(99u);
	uint wFirst = WaveReadLaneFirst(42u);
	bool waveOk = (wSize >= 4u) && (wSum == wSize) && (wCnt == wSize) &&
		      (wPref == wLane) && (wMin == 17u) && (wMax == 99u) && (wFirst == 42u);

	/* 64-bit integer read + Texture2D load via ResourceDescriptorHeap[] */
	StructuredBuffer<uint64_t> keyBuf = ResourceDescriptorHeap[gBufIdx];
	uint64_t key = keyBuf[px.x & 15u];
	uint64_t h64 = ((uint64_t)px.x << 32) | (uint64_t)px.y;
	h64 = (h64 ^ key) * 6364136223846793005ULL + 1442695040888963407ULL;
	float hTint = (float)((uint)((h64 >> 56) & 63u)) / 255.0f;

	Texture2D<float4> tex = ResourceDescriptorHeap[gTexIdx];
	float4 tcol = tex.Load(int3(px.x & 15u, px.y & 15u, 0));

	float u = (((float)px.x + 0.5f) / (float)gW) * 2.0f - 1.0f;
	float v = 1.0f - (((float)px.y + 0.5f) / (float)gH) * 2.0f;

	RayDesc ray;
	ray.Origin = float3(u, v, -1.0f);
	ray.Direction = float3(0.0f, 0.0f, 1.0f);
	ray.TMin = 0.001f;
	ray.TMax = 10.0f;

	Sm66Payload p;
	p.color = float4(0.0f, 0.0f, 0.0f, 1.0f);
	TraceRay(gScene, RAY_FLAG_NONE, gMask, 0, 1, 0, ray, p);

	/* Modulate HitSm66 (a==0.5) by ResourceDescriptorHeap Texture2D sample; keep HitSm63/MissSm65 clean */
	float3 base = (p.color.a < 0.75f) ? (p.color.rgb * tcol.rgb) : p.color.rgb;
	float3 col = waveOk ? saturate(base + float3(hTint, 0.0f, hTint * 0.5f))
			    : float3(1.0f, 0.0f, 1.0f);

	RWStructuredBuffer<uint> outBuf = ResourceDescriptorHeap[gUavIdx];
	outBuf[px.y * gW + px.x] = pack_rgba8(float4(col, 1.0f));
}

[shader("closesthit")]
void ClosestHitSm66(inout Sm66Payload p, in BuiltInTriangleIntersectionAttributes attr)
{
	uint2 px = DispatchRaysIndex().xy;
	uint64_t k = ((uint64_t)(InstanceID() + 3u) << 32) | ((uint64_t)px.x << 16) | (uint64_t)px.y;
	uint64_t m = (k >> 16) ^ (k * 2862933555777941757ULL + 3037000493ULL);
	float f64 = (float)((uint)((m >> 48) & 31u)) / 255.0f;

	p.color = float4(saturate(gLocalCol.rgb + float3(0.0f, f64, attr.barycentrics.x * 0.25f)), 0.5f);
}
