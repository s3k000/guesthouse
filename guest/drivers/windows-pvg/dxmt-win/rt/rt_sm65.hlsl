// SPDX-License-Identifier: MIT
//
// Shader Model 6.5 DXR library (lib_6_5) linked alongside lib_6_6 and lib_6_3
// in case rt_sm66. Uses inline RayQuery inside a miss shader (DXR 1.1 / SM 6.5).

RaytracingAccelerationStructure gScene : register(t0);

struct Sm65Payload {
	float4 color;
};

[shader("miss")]
void MissSm65(inout Sm65Payload p)
{
	uint2 px = DispatchRaysIndex().xy;
	uint2 dims = DispatchRaysDimensions().xy;
	/* Perform a quick inline RayQuery (SM 6.5 / DXR 1.1) along +Y away from scene */
	RayDesc rq;
	rq.Origin = float3(0.0f, 5.0f, 0.0f);
	rq.Direction = float3(0.0f, 1.0f, 0.0f);
	rq.TMin = 0.001f;
	rq.TMax = 2.0f;
	RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> q;
	q.TraceRayInline(gScene, RAY_FLAG_NONE, 0xFFu, rq);
	q.Proceed();
	bool hitSky = (q.CommittedStatus() != COMMITTED_NOTHING);
	float u = (float)px.x / (float)max(dims.x, 1u);
	float v = (float)px.y / (float)max(dims.y, 1u);
	p.color = hitSky ? float4(1.0f, 0.0f, 0.0f, 1.0f)
			 : float4(0.08f + 0.12f * u, 0.14f + 0.18f * v, 0.30f + 0.15f * u, 1.0f);
}
