// SPDX-License-Identifier: MIT
//
// Spatial bilateral denoiser + composite compute pass (cs_6_5):
//   Uses groupshared 12x12 tile memory for edge-stopping 5x5 filtering of noisy
//   RT shadow, RT AO, and RT reflection textures using raster G-buffer normals
//   and world positions, then composites with inline PS RayQuery contact shadows.
// Root signature:
//   0: b0 DenoiseCB (root CBV)
//   1: descriptor table SRV t0..t5 (Pos, Norm, Alb, Shadow, Refl, AO)
//   2: u0 RWStructuredBuffer<uint> gOut (root UAV)

Texture2D<float4> gGBufPos : register(t0);
Texture2D<float4> gGBufNorm : register(t1);
Texture2D<float4> gGBufAlb : register(t2);
Texture2D<float> gShadowIn : register(t3);
Texture2D<float4> gReflIn : register(t4);
Texture2D<float> gAoIn : register(t5);

RWStructuredBuffer<uint> gOut : register(u0);

cbuffer DenoiseCB : register(b0)
{
	float4 gLightPos;
	uint4 gDims; /* w, h, outW, mode (0=2x2 quad view, 1=full composite) */
};

groupshared float4 sPos[12][12];
groupshared float4 sNorm[12][12];
groupshared float4 sRefl[12][12];
groupshared float2 sShAo[12][12];

static uint pack_rgba8(float4 c)
{
	uint r = (uint)round(saturate(c.r) * 255.0f);
	uint g = (uint)round(saturate(c.g) * 255.0f);
	uint b = (uint)round(saturate(c.b) * 255.0f);
	uint a = (uint)round(saturate(c.a) * 255.0f);
	return r | (g << 8) | (b << 16) | (a << 24);
}

static float3 tonemap(float3 c)
{
	c = max(c, 0.0f);
	c = c / (1.0f + c);
	return pow(c, 1.0f / 2.2f);
}

[numthreads(8, 8, 1)]
void cs_denoise(uint3 dtid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
	int2 base = int2(gid.xy) * 8 - int2(2, 2);
	uint tid = gtid.y * 8u + gtid.x;

	/* Collaboratively load 12x12 = 144 tile texels across 64 threads (bounded 3 iterations) */
	for (uint idx = tid; idx < 144u; idx += 64u) {
		uint ty = idx / 12u;
		uint tx = idx % 12u;
		int2 p = clamp(base + int2(tx, ty), int2(0, 0), int2((int)gDims.x - 1, (int)gDims.y - 1));
		sPos[ty][tx] = gGBufPos.Load(int3(p, 0));
		sNorm[ty][tx] = gGBufNorm.Load(int3(p, 0));
		sRefl[ty][tx] = gReflIn.Load(int3(p, 0));
		sShAo[ty][tx] = float2(gShadowIn.Load(int3(p, 0)), gAoIn.Load(int3(p, 0)));
	}
	GroupMemoryBarrierWithGroupSync();

	if (dtid.x >= gDims.x || dtid.y >= gDims.y)
		return;

	uint cx = gtid.x + 2u;
	uint cy = gtid.y + 2u;
	float4 cPos = sPos[cy][cx];
	float4 cNorm = sNorm[cy][cx];
	float4 cAlb = gGBufAlb.Load(int3(dtid.xy, 0));
	bool isBg = dot(cNorm.xyz, cNorm.xyz) < 0.1f;

	float denSh = 1.0f;
	float denAo = 1.0f;
	float3 denRefl = sRefl[cy][cx].rgb;

	if (!isBg) {
		float3 n0 = normalize(cNorm.xyz);
		float3 p0 = cPos.xyz;
		float wSum = 0.0f;
		float shAcc = 0.0f;
		float aoAcc = 0.0f;
		float3 rfAcc = float3(0.0f, 0.0f, 0.0f);

		for (int dy = -2; dy <= 2; dy++) {
			for (int dx = -2; dx <= 2; dx++) {
				uint sx = (uint)((int)cx + dx);
				uint sy = (uint)((int)cy + dy);
				float4 sn = sNorm[sy][sx];
				if (dot(sn.xyz, sn.xyz) < 0.1f)
					continue;
				float3 n1 = normalize(sn.xyz);
				float3 dp = sPos[sy][sx].xyz - p0;
				float wn = pow(saturate(dot(n0, n1)), 16.0f);
				float wp = exp(-dot(dp, dp) * 6.0f);
				float wg = exp(-(float)(dx * dx + dy * dy) * 0.25f);
				float w = max(wn * wp * wg, 1e-4f);
				shAcc += sShAo[sy][sx].x * w;
				aoAcc += sShAo[sy][sx].y * w;
				rfAcc += sRefl[sy][sx].rgb * w;
				wSum += w;
			}
		}
		float inv = 1.0f / max(wSum, 1e-4f);
		denSh = shAcc * inv;
		denAo = aoAcc * inv;
		denRefl = rfAcc * inv;
	}

	float3 comp;
	if (isBg) {
		comp = float3(0.06f, 0.09f, 0.16f);
	} else {
		float3 n0 = normalize(cNorm.xyz);
		float3 toL = gLightPos.xyz - cPos.xyz;
		float dist = max(length(toL), 0.1f);
		float ndotl = saturate(dot(n0, toL / dist));
		float att = 3.2f / (1.0f + 0.18f * dist * dist);
		float vis = denSh * (0.35f + 0.65f * cAlb.a);
		float reflW = saturate(1.0f - cPos.a) * 0.45f;
		float3 direct = cAlb.rgb * (ndotl * att * vis);
		float3 ambient = cAlb.rgb * (0.28f * denAo);
		comp = tonemap(direct + ambient + denRefl * reflW);
	}

	uint outW = gDims.z;
	if (gDims.w == 0u) {
		/* 2x2 diagnostic quad-view:
		 * TL: Final denoised composite     TR: Denoised RT shadows + PS RayQuery contact
		 * BL: Denoised RT reflections      BR: Denoised RT ambient occlusion */
		uint x0 = dtid.x, y0 = dtid.y;
		uint x1 = dtid.x + gDims.x, y1 = dtid.y + gDims.y;
		gOut[y0 * outW + x0] = pack_rgba8(float4(comp, 1.0f));
		gOut[y0 * outW + x1] = pack_rgba8(float4(denSh, cAlb.a, denSh * cAlb.a, 1.0f));
		gOut[y1 * outW + x0] = pack_rgba8(float4(tonemap(denRefl), 1.0f));
		gOut[y1 * outW + x1] = pack_rgba8(float4(denAo, denAo, denAo, 1.0f));
	} else {
		gOut[dtid.y * outW + dtid.x] = pack_rgba8(float4(comp, 1.0f));
	}
}
