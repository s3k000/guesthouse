// SPDX-License-Identifier: MIT
// Reversed depth + depth copy + MSAA region resolve + 4-RT MRT BeginRenderPass
// + aliased placed textures + WickedEngine wave & quad operations.

#define PASS_RS \
	"RootConstants(num32BitConstants=8, b0), " \
	"DescriptorTable(" \
		"SRV(t0, numDescriptors=6, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, numDescriptors=4, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE)" \
	"), " \
	"StaticSampler(s100, addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP, addressW=TEXTURE_ADDRESS_CLAMP, filter=FILTER_MIN_MAG_MIP_POINT)"

cbuffer PassPush : register(b0)
{
	float p_x0;
	float p_y0;
	float p_x1;
	float p_y1;
	float p_z;
	uint  p_id;
	uint  p_col;
	uint  p_mode;
};

Texture2D<float>  t_depth : register(t0);
Texture2D<float4> t_rt0   : register(t1);
Texture2D<uint>   t_rt1   : register(t2);
Texture2D<float2> t_rt2   : register(t3);
Texture2D<float4> t_rt3   : register(t4);
Texture2D<float4> t_extra : register(t5);

RWTexture2D<unorm float4> u_vis  : register(u0);
RWByteAddressBuffer       u_buf  : register(u1);
RWTexture2D<float4>       u_hdr  : register(u2);
RWTexture2D<uint>         u_u32  : register(u3);

SamplerState s_pt : register(s100);

struct TriVSOut
{
	float4 pos : SV_Position;
	float2 uv  : TEXCOORD0;
};

[RootSignature(PASS_RS)]
TriVSOut vs_quad_z(uint vid : SV_VertexID)
{
	static const uint idx[6] = { 0, 1, 2, 2, 1, 3 };
	uint k = idx[vid];
	float x = ((k & 1u) != 0u) ? p_x1 : p_x0;
	float y = ((k & 2u) != 0u) ? p_y1 : p_y0;
	TriVSOut o;
	o.pos = float4(x, y, p_z, 1.0);
	o.uv = float2(((k & 1u) != 0u) ? 1.0 : 0.0, ((k & 2u) != 0u) ? 1.0 : 0.0);
	return o;
}

static float4 unpack_rgba8(uint c)
{
	return float4(
		(float)((c >>  0u) & 0xFFu) / 255.0,
		(float)((c >>  8u) & 0xFFu) / 255.0,
		(float)((c >> 16u) & 0xFFu) / 255.0,
		(float)((c >> 24u) & 0xFFu) / 255.0
	);
}

[RootSignature(PASS_RS)]
TriVSOut vs_tri_z(uint vid : SV_VertexID)
{
	// Centered small triangle when p_mode==0, fullscreen triangle when p_mode==1.
	float2 p;
	if (p_mode == 0u) {
		static const float2 tri[3] = {
			float2( 0.0,  0.5),
			float2( 0.5, -0.5),
			float2(-0.5, -0.5),
		};
		p = tri[vid];
	} else {
		static const float2 fs[3] = {
			float2(-1.0, -1.0),
			float2(-1.0,  3.0),
			float2( 3.0, -1.0),
		};
		p = fs[vid];
	}
	TriVSOut o;
	o.pos = float4(p, p_z, 1.0);
	o.uv = p * 0.5 + 0.5;
	return o;
}

[RootSignature(PASS_RS)]
uint ps_id_only(TriVSOut i) : SV_Target
{
	return p_id;
}

[RootSignature(PASS_RS)]
float4 ps_color_only(TriVSOut i) : SV_Target
{
	float4 c = unpack_rgba8(p_col);
	if (p_x0 > 1.5)
		return c;
	return float4(c.rgb * (0.75 + 0.25 * i.uv.x), c.a);
}

struct MRT4Out
{
	float4 rt0 : SV_Target0; // R11G11B10_FLOAT
	uint   rt1 : SV_Target1; // R32_UINT (primitiveID)
	float2 rt2 : SV_Target2; // R16G16_FLOAT (velocity)
	float4 rt3 : SV_Target3; // R10G10B10A2_UNORM (normal/roughness)
};

[RootSignature(PASS_RS)]
MRT4Out ps_mrt4(TriVSOut i)
{
	MRT4Out o;
	float4 c = unpack_rgba8(p_col);
	o.rt0 = float4(c.r * 1.5, c.g * 1.25, c.b * 1.0, 1.0);
	o.rt1 = p_id;
	o.rt2 = float2(0.25 + 0.5 * i.uv.x, -0.5 + i.uv.y);
	o.rt3 = float4(0.1 + 0.8 * i.uv.x, 0.2 + 0.6 * i.uv.y, 0.75, 1.0);
	return o;
}

// Composite 4 MRTs + depth (or resolved color + copied depth) into 64x64 visual + float readback
[RootSignature(PASS_RS)]
[numthreads(8, 8, 1)]
void cs_composite_pass(uint3 DTid : SV_DispatchThreadID)
{
	if (DTid.x >= 64 || DTid.y >= 64)
		return;
	float4 vis = float4(0, 0, 0, 1);
	if (p_mode == 0) {
		// Depth copy + resolve composite:
		// Q0 (top-left): resolved R11G11B10F color
		// Q1 (top-right): copied D32_FLOAT (R32_FLOAT SRV)
		// Q2 (bot-left): resolved RGBA8 MSAA color
		// Q3 (bot-right): resolved D32_FLOAT (MIN/MAX)
		uint2 p = uint2((DTid.x & 31u) * 2u, (DTid.y & 31u) * 2u);
		if (DTid.y < 32 && DTid.x < 32) {
			vis = float4(t_rt0.Load(int3(p, 0)).rgb, 1.0);
		} else if (DTid.y < 32 && DTid.x >= 32) {
			float d = t_depth.Load(int3(p, 0));
			vis = float4(d, d * 0.5, 1.0 - d, 1.0);
		} else if (DTid.y >= 32 && DTid.x < 32) {
			vis = float4(t_rt3.Load(int3(p, 0)).rgb, 1.0);
		} else {
			float rd = t_extra.Load(int3(p, 0)).r;
			vis = float4(rd, rd, rd * 0.5, 1.0);
		}
	} else if (p_mode == 1u) {
		// 4-MRT + aliased texture composite:
		// Q0: RT0 (R11G11B10F) / 1.5
		// Q1: RT1 (R32_UINT) decoded color
		// Q2: RT2 (R16G16F) mapped to [0,1]
		// Q3: RT3 (R10G10B10A2) * aliased postprocess check
		uint2 p = uint2((DTid.x & 31u) * 2u, (DTid.y & 31u) * 2u);
		if (DTid.y < 32 && DTid.x < 32) {
			vis = float4(t_rt0.Load(int3(p, 0)).rgb / 1.5, 1.0);
		} else if (DTid.y < 32 && DTid.x >= 32) {
			uint id = t_rt1.Load(int3(p, 0));
			vis = float4((float)(id & 0xFFu) / 255.0, (float)((id >> 8u) & 0xFFu) / 255.0, (float)((id >> 16u) & 0xFFu) / 255.0, 1.0);
		} else if (DTid.y >= 32 && DTid.x < 32) {
			float2 vel = t_rt2.Load(int3(p, 0));
			vis = float4(saturate(vel.x), saturate(vel.y * 0.5 + 0.5), 0.25, 1.0);
		} else {
			float3 n = t_rt3.Load(int3(p, 0)).rgb;
			float3 al = t_extra.Load(int3(p, 0)).rgb;
			vis = float4(saturate(n * 0.5 + al * 0.5), 1.0);
		}
	} else {
		// p_mode == 2: Copy a 32x32 D32S8 pass tile into quadrant p_id (0..3) of u_vis
		// and record center (16,16) and corner (2,2) RGB + depth + ID in u_buf.
		if (DTid.x >= 32 || DTid.y >= 32)
			return;
		uint qx = (p_id & 1u) * 32u;
		uint qy = ((p_id >> 1u) & 1u) * 32u;
		float3 col = t_rt0.Load(int3(DTid.xy, 0)).rgb;
		u_vis[uint2(qx + DTid.x, qy + DTid.y)] = float4(saturate(col), 1.0);
		if (DTid.x == 16 && DTid.y == 16) {
			uint off = p_id * 48u;
			float z = t_depth.Load(int3(16, 16, 0));
			uint id = t_rt1.Load(int3(16, 16, 0));
			u_buf.Store4(off +  0u, uint4(asuint(col.r), asuint(col.g), asuint(col.b), asuint(z)));
			u_buf.Store (off + 16u, id);
		}
		if (DTid.x == 2 && DTid.y == 2) {
			uint off = p_id * 48u + 24u;
			float z = t_depth.Load(int3(2, 2, 0));
			uint id = t_rt1.Load(int3(2, 2, 0));
			u_buf.Store4(off +  0u, uint4(asuint(col.r), asuint(col.g), asuint(col.b), asuint(z)));
			u_buf.Store (off + 16u, id);
		}
		return;
	}
	u_vis[DTid.xy] = saturate(vis);
	// Record 4 center-of-quadrant sample pixels into u_buf (4 * 16 bytes)
	if (DTid.x == 16 && DTid.y == 16) u_buf.Store4(0u,  asuint(vis));
	if (DTid.x == 48 && DTid.y == 16) u_buf.Store4(16u, asuint(vis));
	if (DTid.x == 16 && DTid.y == 48) u_buf.Store4(32u, asuint(vis));
	if (DTid.x == 48 && DTid.y == 48) u_buf.Store4(48u, asuint(vis));
}

// Fill aliased placed texture (R11G11B10_FLOAT) in compute after aliasing barrier
[RootSignature(PASS_RS)]
[numthreads(8, 8, 1)]
void cs_fill_alias(uint3 DTid : SV_DispatchThreadID)
{
	if (DTid.x >= 64 || DTid.y >= 64)
		return;
	u_hdr[DTid.xy] = float4(0.2, 0.8, 0.6, 1.0);
}

// WickedEngine wave operations: visibility_resolveCS pattern + quad & prefix ops
groupshared uint g_bin_mask;

static uint2 remap_quads(uint gi)
{
	return uint2(((gi >> 1u) & 6u) | (gi & 1u), ((gi >> 3u) & 6u) | ((gi >> 1u) & 1u));
}

[RootSignature(PASS_RS)]
[numthreads(64, 1, 1)]
void cs_wave_ops(uint3 Gid : SV_GroupID, uint gi : SV_GroupIndex)
{
	if (gi == 0)
		g_bin_mask = 0u;
	GroupMemoryBarrierWithGroupSync();

	uint2 qxy = remap_quads(gi);
	uint bin = (qxy.x + qxy.y) & 7u;
	uint wmask = WaveActiveBitOr(1u << bin);
	if (WaveIsFirstLane())
		InterlockedOr(g_bin_mask, wmask);
	GroupMemoryBarrierWithGroupSync();

	// QuadReadAcrossX / Y min-depth reduction exactly like visibility_resolveCS!
	float d = ((float)(qxy.x + qxy.y * 8u + 1u)) / 64.0;
	float dx = QuadReadAcrossX(d);
	float qx = min(d, dx);
	float dy = QuadReadAcrossY(qx);
	float qmin = min(qx, dy);

	uint lane = WaveGetLaneIndex();
	uint wcnt = WaveGetLaneCount();
	uint psum = WavePrefixSum(1u);
	uint asum = WaveActiveSum(1u);
	uint4 bal = WaveActiveBallot((lane & 1u) == 0u);
	uint first_val = WaveReadLaneFirst(gi + 10u);

	if (Gid.x == 0) {
		uint off = gi * 32u;
		u_buf.Store(off + 0u,  g_bin_mask);
		u_buf.Store(off + 4u,  asuint(qmin));
		u_buf.Store(off + 8u,  psum);
		u_buf.Store(off + 12u, asum);
		u_buf.Store(off + 16u, bal.x);
		u_buf.Store(off + 20u, first_val);
		u_buf.Store(off + 24u, wcnt);
		u_buf.Store(off + 28u, (qxy.y << 8u) | qxy.x);
	}
	uint2 px = Gid.xy * 8u + qxy;
	if (px.x < 64 && px.y < 64) {
		float b_ok = (psum == lane && asum == wcnt) ? 1.0 : 0.0;
		u_vis[px] = float4(qmin, (float)(g_bin_mask & 0xFFu) / 255.0, b_ok, 1.0);
	}
}
