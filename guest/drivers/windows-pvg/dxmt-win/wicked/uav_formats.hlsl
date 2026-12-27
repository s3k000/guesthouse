// SPDX-License-Identifier: MIT
// Typed UAV stores/loads across WickedEngine formats, float4 vs min16float4,
// partial write masks, R32_UINT typeless packed stores, and tonemapCS ACES replica.

#define UAV_RS \
	"RootConstants(num32BitConstants=8, b0), " \
	"DescriptorTable(" \
		"SRV(t0, numDescriptors=4, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, numDescriptors=4, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE)" \
	"), " \
	"DescriptorTable(" \
		"SRV(t0, space=2, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=3, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=4, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, space=100, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, space=101, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, space=102, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, space=103, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, space=104, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, space=105, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE)" \
	"), " \
	"StaticSampler(s100, addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP, addressW=TEXTURE_ADDRESS_CLAMP, filter=FILTER_MIN_MAG_MIP_LINEAR), " \
	"StaticSampler(s103, addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP, addressW=TEXTURE_ADDRESS_CLAMP, filter=FILTER_MIN_MAG_MIP_POINT)"

cbuffer Push : register(b0)
{
	uint p_mode;
	uint p_tex_idx;
	uint p_uav_idx;
	uint p_buf_idx;
	uint p_w;
	uint p_h;
	uint p_extra0;
	uint p_extra1;
};

Texture2D<float4> t_direct_f4 : register(t0);
Texture2D<min16float4> t_direct_h4 : register(t1);
RWTexture2D<float4> u_direct_f4 : register(u0);
RWTexture2D<min16float4> u_direct_h4 : register(u1);
RWTexture2D<unorm float4> u_vis : register(u2);
RWByteAddressBuffer u_out : register(u3);

Texture2D<float4> bind_tex_f4[] : register(t0, space2);
Texture2D<min16float4> bind_tex_h4[] : register(t0, space3);
ByteAddressBuffer bind_raw[] : register(t0, space4);
RWTexture2D<float4> bind_rw_f4[] : register(u0, space100);
RWTexture2D<min16float4> bind_rw_h4[] : register(u0, space101);
RWTexture2D<min16float3> bind_rw_h3[] : register(u0, space102);
RWTexture2D<float3> bind_rw_f3[] : register(u0, space103);
RWTexture2D<float2> bind_rw_f2[] : register(u0, space104);
RWTexture2D<uint> bind_rw_u1[] : register(u0, space105);

SamplerState s_lin : register(s100);
SamplerState s_pt : register(s103);

static float4 test_color(uint2 xy, bool hdr)
{
	float u = ((float)xy.x + 0.5) / (float)p_w;
	float v = ((float)xy.y + 0.5) / (float)p_h;
	if (hdr)
		return float4(2.25 + 0.5 * u, 1.375 + 0.25 * v, 0.6875 + 0.25 * (1.0 - u), 0.75);
	return float4(0.1875 + 0.625 * u, 0.25 + 0.5 * v, 0.75 - 0.5 * u, 0.6875);
}

[RootSignature(UAV_RS)]
[numthreads(8, 8, 1)]
void cs_uav_store_f4(uint3 DTid : SV_DispatchThreadID)
{
	if (DTid.x >= p_w || DTid.y >= p_h)
		return;
	float4 c = test_color(DTid.xy, (p_mode & 1) != 0);
	if ((p_mode & 2) != 0)
		u_direct_f4[DTid.xy] = c;
	else
		bind_rw_f4[p_uav_idx][DTid.xy] = c;
}

[RootSignature(UAV_RS)]
[numthreads(8, 8, 1)]
void cs_uav_store_h4(uint3 DTid : SV_DispatchThreadID)
{
	if (DTid.x >= p_w || DTid.y >= p_h)
		return;
	min16float4 c = (min16float4)test_color(DTid.xy, (p_mode & 16) != 0);
	uint m = p_mode & 15;
	if (m == 0)
		bind_rw_h4[p_uav_idx][DTid.xy] = c;
	else if (m == 1)
		bind_rw_f4[p_uav_idx][DTid.xy] = c;
	else if (m == 2)
		bind_rw_h3[p_uav_idx][DTid.xy] = c.xyz;
	else if (m == 3)
		bind_rw_f3[p_uav_idx][DTid.xy] = (float3)c.xyz;
	else if (m == 4)
		bind_rw_f2[p_uav_idx][DTid.xy] = (float2)c.xy;
	else if (m == 5)
		u_direct_h4[DTid.xy] = c;
	else
		u_direct_f4[DTid.xy] = c;
}

[RootSignature(UAV_RS)]
[numthreads(8, 8, 1)]
void cs_uav_rmw_partial(uint3 DTid : SV_DispatchThreadID)
{
	if (DTid.x >= p_w || DTid.y >= p_h)
		return;
	if (p_mode == 0) {
		float4 v = bind_rw_f4[p_uav_idx][DTid.xy];
		v.g = 0.75;
		v.b = 0.375;
		bind_rw_f4[p_uav_idx][DTid.xy] = v;
	} else if (p_mode == 1) {
		min16float4 v = bind_rw_h4[p_uav_idx][DTid.xy];
		v.xy = min16float2(0.25, 0.875);
		bind_rw_h4[p_uav_idx][DTid.xy] = v;
	} else if (p_mode == 2) {
		float4 v = u_direct_f4[DTid.xy];
		v.b = 0.625;
		u_direct_f4[DTid.xy] = v;
	} else {
		min16float3 v = bind_rw_h3[p_uav_idx][DTid.xy];
		v.y = (min16float)0.5;
		bind_rw_h3[p_uav_idx][DTid.xy] = v;
	}
}

static uint pack_r11g11b10f(float3 rgb)
{
	uint r = (f32tof16(max(rgb.r, 0.0)) >> 4) & 0x7FFu;
	uint g = (f32tof16(max(rgb.g, 0.0)) >> 4) & 0x7FFu;
	uint b = (f32tof16(max(rgb.b, 0.0)) >> 5) & 0x3FFu;
	return r | (g << 11) | (b << 22);
}

[RootSignature(UAV_RS)]
[numthreads(8, 8, 1)]
void cs_uav_pack_r32(uint3 DTid : SV_DispatchThreadID)
{
	if (DTid.x >= p_w || DTid.y >= p_h)
		return;
	float4 c = test_color(DTid.xy, p_mode == 0);
	uint packed = 0;
	if (p_mode == 0) {
		packed = pack_r11g11b10f(c.rgb);
	} else if (p_mode == 1) {
		uint r = (uint)(saturate(c.r) * 1023.0 + 0.5);
		uint g = (uint)(saturate(c.g) * 1023.0 + 0.5);
		uint b = (uint)(saturate(c.b) * 1023.0 + 0.5);
		uint a = (uint)(saturate(c.a) * 3.0 + 0.5);
		packed = r | (g << 10) | (b << 20) | (a << 30);
	} else {
		uint r = (uint)(saturate(c.r) * 255.0 + 0.5);
		uint g = (uint)(saturate(c.g) * 255.0 + 0.5);
		uint b = (uint)(saturate(c.b) * 255.0 + 0.5);
		uint a = (uint)(saturate(c.a) * 255.0 + 0.5);
		packed = r | (g << 8) | (b << 16) | (a << 24);
	}
	bind_rw_u1[p_uav_idx][DTid.xy] = packed;
}

[RootSignature(UAV_RS)]
[numthreads(8, 8, 1)]
void cs_srv_readback(uint3 DTid : SV_DispatchThreadID)
{
	if (DTid.x >= p_w || DTid.y >= p_h)
		return;
	float2 uv = ((float2)DTid.xy + 0.5) / float2((float)p_w, (float)p_h);
	float4 v = 0;
	if (p_mode == 0)
		v = bind_tex_f4[p_tex_idx].Load(int3(DTid.xy, 0));
	else if (p_mode == 1)
		v = (float4)bind_tex_h4[p_tex_idx].SampleLevel(s_lin, uv, 0);
	else if (p_mode == 2)
		v = bind_tex_f4[p_tex_idx].SampleLevel(s_lin, uv, 0);
	else if (p_mode == 3)
		v = (float4)bind_tex_h4[p_tex_idx].Load(int3(DTid.xy, 0));
	else if (p_mode == 4)
		v = t_direct_f4.Load(int3(DTid.xy, 0));
	else
		v = (float4)t_direct_h4.SampleLevel(s_lin, uv, 0);

	uint idx = (DTid.y * p_w + DTid.x) * 16;
	u_out.Store4(idx, asuint(v));
	if (p_extra0 != 0)
		u_vis[DTid.xy] = saturate(v);
}

static const min16float3x3 ACESIn = {
	{ 0.59719, 0.35458, 0.04823 },
	{ 0.07600, 0.90834, 0.01566 },
	{ 0.02840, 0.13383, 0.83777 }
};
static const min16float3x3 ACESOut = {
	{  1.60475, -0.53108, -0.07367 },
	{ -0.10208,  1.10813, -0.00605 },
	{ -0.00327, -0.07276,  1.07602 }
};

static min16float3 aces_fit(min16float3 c)
{
	c = mul(ACESIn, c);
	c = clamp(c, (min16float)0.0, (min16float)100.0);
	min16float3 a = c * (c + (min16float)0.0245786) - (min16float)0.000090537;
	min16float3 b = c * ((min16float)0.983729 * c + (min16float)0.4329510) + (min16float)0.238081;
	c = a / b;
	c = mul(ACESOut, c);
	return saturate(c);
}

[RootSignature(UAV_RS)]
[numthreads(8, 8, 1)]
void cs_tonemap_aces(uint3 DTid : SV_DispatchThreadID)
{
	if (DTid.x >= p_w || DTid.y >= p_h)
		return;
	float2 uv = ((float2)DTid.xy + 0.5) / float2((float)p_w, (float)p_h);
	min16float4 res = bind_tex_h4[p_tex_idx].SampleLevel(s_lin, uv, 0);
#if __SHADER_TARGET_MAJOR > 6 || __SHADER_TARGET_MINOR >= 2
	min16float exp_val = (min16float)bind_raw[p_buf_idx].Load<float>(0);
#else
	min16float exp_val = (min16float)asfloat(bind_raw[p_buf_idx].Load(0));
#endif
	res.rgb *= exp_val;
	res.rgb = aces_fit(res.rgb);
	res.rgb = pow(max(res.rgb, (min16float)1e-5), (min16float)(1.0 / 2.2));
	res = clamp(res, (min16float)0.0, (min16float)65504.0);
	bind_rw_f4[p_uav_idx][DTid.xy] = res;
}
