// SPDX-License-Identifier: MIT
//
// Hybrid deferred G-buffer raster pass with inline DXR 1.1 RayQuery in pixel shader
// (vs_6_5 + ps_6_5).
// Root signature:
//   0: b0 CBV (GbufCB)
//   1: t0 TLAS (root SRV)

cbuffer GbufCB : register(b0)
{
	float4x4 gViewProj;
	float4 gLightPos;
	float4 gParams;
};

RaytracingAccelerationStructure gScene : register(t0);

struct VSIn {
	float3 pos : POSITION;
	float3 norm : NORMAL;
	float4 colRough : COLOR0;
};

struct VSOut {
	float4 svPos : SV_Position;
	float3 wPos : TEXCOORD0;
	float3 wNorm : TEXCOORD1;
	float4 colRough : TEXCOORD2;
};

struct PSOut {
	float4 rt0 : SV_Target0; /* worldPos.xyz, roughness */
	float4 rt1 : SV_Target1; /* worldNorm.xyz, metallic */
	float4 rt2 : SV_Target2; /* albedo.rgb, inline PS RayQuery contact visibility */
};

VSOut vs_gbuf(VSIn v)
{
	VSOut o;
	o.svPos = mul(gViewProj, float4(v.pos, 1.0f));
	o.wPos = v.pos;
	o.wNorm = v.norm;
	o.colRough = v.colRough;
	return o;
}

PSOut ps_gbuf(VSOut i)
{
	PSOut o;
	float3 n = normalize(i.wNorm);
	float3 toL = gLightPos.xyz - i.wPos;
	float dist = length(toL);
	float3 dir = toL / max(dist, 0.0001f);

	float rqVis = 1.0f;
	if (dot(n, dir) > 0.0f) {
		RayDesc ray;
		ray.Origin = i.wPos + n * 0.015f;
		ray.Direction = dir;
		ray.TMin = 0.002f;
		ray.TMax = max(dist - 0.03f, 0.01f);

		RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> rq;
		rq.TraceRayInline(gScene, RAY_FLAG_NONE, 0xFFu, ray);
		for (uint step = 0u; step < 64u && rq.Proceed(); step++) {
		}
		if (rq.CommittedStatus() != COMMITTED_NOTHING)
			rqVis = 0.0f;
	}

	o.rt0 = float4(i.wPos, i.colRough.a);
	o.rt1 = float4(n, gParams.x);
	o.rt2 = float4(i.colRough.rgb, rqVis);
	return o;
}
