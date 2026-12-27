// SPDX-License-Identifier: MIT
// Mip and array/3D slice UAVs, plus miniature 4-stage WickedEngine sky LUT pipeline.

#define MIP_SKY_RS \
	"RootConstants(num32BitConstants=8, b0), " \
	"DescriptorTable(" \
		"SRV(t0, numDescriptors=4, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, numDescriptors=8, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE)" \
	"), " \
	"StaticSampler(s100, addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP, addressW=TEXTURE_ADDRESS_CLAMP, filter=FILTER_MIN_MAG_MIP_LINEAR), " \
	"StaticSampler(s103, addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP, addressW=TEXTURE_ADDRESS_CLAMP, filter=FILTER_MIN_MAG_MIP_POINT)"

cbuffer Push : register(b0)
{
	uint p_w;
	uint p_h;
	uint p_slice;
	uint p_mode;
	float p_f0;
	float p_f1;
	float p_f2;
	float p_f3;
};

Texture2D<float> t_depth_mips : register(t0);
Texture2DArray<float4> t_arr : register(t1);
Texture3D<float4> t_vol : register(t2);
Texture2D<min16float4> t_lut0 : register(t3);

RWTexture2D<float> u_mip0 : register(u0);
RWTexture2D<float> u_mip1 : register(u1);
RWTexture2D<float> u_mip2 : register(u2);
RWTexture2D<float> u_mip3 : register(u3);
RWTexture2D<float> u_mip4 : register(u4);
RWTexture2DArray<float4> u_arr : register(u5);
RWTexture3D<float4> u_vol : register(u6);
RWTexture2D<float4> u_out_tex : register(u7);

SamplerState s_lin : register(s100);
SamplerState s_pt : register(s103);

[RootSignature(MIP_SKY_RS)]
[numthreads(8, 8, 1)]
void cs_mip_write(uint3 DTid : SV_DispatchThreadID)
{
	if (DTid.x < 64 && DTid.y < 64)
		u_mip0[DTid.xy] = 0.20 + 0.05 * ((float)DTid.x / 64.0);
	if (DTid.x < 32 && DTid.y < 32)
		u_mip1[DTid.xy] = 0.40 + 0.05 * ((float)DTid.y / 32.0);
	if (DTid.x < 16 && DTid.y < 16)
		u_mip2[DTid.xy] = 0.60;
	if (DTid.x < 8 && DTid.y < 8)
		u_mip3[DTid.xy] = 0.75;
	if (DTid.x < 4 && DTid.y < 4)
		u_mip4[DTid.xy] = 0.90;
}

[RootSignature(MIP_SKY_RS)]
[numthreads(8, 8, 1)]
void cs_array_write(uint3 DTid : SV_DispatchThreadID)
{
	if (DTid.x >= 32 || DTid.y >= 32)
		return;
	uint s = p_slice;
	float3 col = float3(
		((s & 1) != 0) ? 0.85 : 0.15,
		((s & 2) != 0) ? 0.75 : 0.20,
		((s & 4) != 0) ? 0.90 : 0.25
	);
	u_arr[uint3(DTid.xy, 0)] = float4(col, 1.0);
}

[RootSignature(MIP_SKY_RS)]
[numthreads(4, 4, 4)]
void cs_vol3d_write(uint3 DTid : SV_DispatchThreadID)
{
	if (DTid.x >= 16 || DTid.y >= 16 || DTid.z >= 8)
		return;
	float3 c = float3(
		((float)DTid.x + 0.5) / 16.0,
		((float)DTid.y + 0.5) / 16.0,
		((float)(DTid.z + p_slice) + 0.5) / 16.0
	);
	u_vol[DTid] = float4(c, 1.0);
}

[RootSignature(MIP_SKY_RS)]
[numthreads(8, 8, 1)]
void cs_mip_array_composite(uint3 DTid : SV_DispatchThreadID)
{
	if (DTid.x >= 64 || DTid.y >= 64)
		return;
	float4 outc = float4(0, 0, 0, 1);
	if (DTid.y < 32 && DTid.x < 32) {
		uint mip = min(4u, DTid.x / 6);
		float2 uv = float2((float)(DTid.x % 6) / 6.0 + 0.08, (float)DTid.y / 32.0);
		float d = t_depth_mips.SampleLevel(s_pt, uv, (float)mip);
		outc = float4(d, d * 0.75, 1.0 - d * 0.5, 1.0);
	} else if (DTid.y < 32 && DTid.x >= 32) {
		uint s = min(5u, (DTid.x - 32) / 5);
		float2 uv = float2((float)((DTid.x - 32) % 5) / 5.0 + 0.1, (float)DTid.y / 32.0);
		outc = float4(t_arr.SampleLevel(s_lin, float3(uv, (float)s), 0).rgb, 1.0);
	} else {
		float3 uvw = float3((float)DTid.x / 64.0, (float)(DTid.y - 32) / 32.0, ((float)(DTid.x / 4) + 0.5) / 16.0);
		outc = float4(t_vol.SampleLevel(s_lin, uvw, 0).rgb, 1.0);
	}
	u_out_tex[DTid.xy] = saturate(outc);
}

// Stage 1: skyAtmosphere_transmittanceLutCS replica -> RGBA16F via RWTexture2D<float4>
[RootSignature(MIP_SKY_RS)]
[numthreads(8, 8, 1)]
void cs_sky_trans(uint3 DTid : SV_DispatchThreadID)
{
	if (DTid.x >= 64 || DTid.y >= 32)
		return;
	float2 uv = ((float2)DTid.xy + 0.5) / float2(64.0, 32.0);
	float air_mass = 1.0 + 8.0 * (1.0 - uv.y) * (1.0 - uv.y);
	float3 rayleigh_ext = float3(0.058, 0.135, 0.331) * air_mass * (0.5 + 0.5 * uv.x);
	float3 transmittance = exp(-rayleigh_ext);
	u_out_tex[DTid.xy] = float4(transmittance, 1.0);
}

// Stage 2: skyAtmosphere_skyViewLutCS replica -> samples transmittanceLUT as Texture2D<min16float4>
[RootSignature(MIP_SKY_RS)]
[numthreads(8, 8, 1)]
void cs_sky_view(uint3 DTid : SV_DispatchThreadID)
{
	if (DTid.x >= 64 || DTid.y >= 32)
		return;
	float2 uv = ((float2)DTid.xy + 0.5) / float2(64.0, 32.0);
	float3 tr = (float3)t_lut0.SampleLevel(s_lin, uv, 0).rgb;
	float3 rayleigh_scat = float3(0.058, 0.135, 0.331);
	float3 L = float3(0, 0, 0);
	[loop]
	for (uint s = 0; s < 16; ++s) {
		float t = ((float)s + 0.5) / 16.0;
		float h = lerp(0.1, 1.0, t * (0.25 + 0.75 * uv.y));
		float3 tr_step = (float3)t_lut0.SampleLevel(s_lin, float2(uv.x, h), 0).rgb;
		L += rayleigh_scat * tr_step * tr * (2.5 / 16.0);
	}
	u_out_tex[DTid.xy] = float4(L * 4.0, 1.0);
}

struct SkyVSOut
{
	float4 pos : SV_Position;
	float2 uv : TEXCOORD0;
};

[RootSignature(MIP_SKY_RS)]
SkyVSOut vs_sky_fs(uint vid : SV_VertexID)
{
	SkyVSOut o;
	float2 p = float2((vid == 1) ? 3.0 : -1.0, (vid == 2) ? -3.0 : 1.0);
	o.pos = float4(p, 0.0, 1.0);
	o.uv = float2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5);
	return o;
}

// Stage 3: skyPS_dynamic replica -> renders skyViewLUT + sun + white clouds into R11G11B10_FLOAT
[RootSignature(MIP_SKY_RS)]
float4 ps_sky_dyn(SkyVSOut i) : SV_Target
{
	float3 sky = (float3)t_lut0.SampleLevel(s_lin, float2(i.uv.x, 1.0 - i.uv.y), 0).rgb;
	// Ground below horizon (bottom quarter)
	if (i.uv.y > 0.75) {
		sky = float3(0.08, 0.10, 0.07);
	} else {
		// Sun disc around (0.75, 0.25)
		float d_sun = length(i.uv - float2(0.75, 0.25));
		if (d_sun < 0.08)
			sky += float3(3.0, 2.8, 2.2);
		// White cloud band around (0.3, 0.4)
		float d_cloud = length((i.uv - float2(0.30, 0.40)) * float2(1.0, 2.5));
		if (d_cloud < 0.20) {
			float a = saturate(1.0 - d_cloud / 0.20);
			sky = lerp(sky, float3(1.2, 1.25, 1.3), a * 0.85);
		}
	}
	return float4(clamp(sky, 0.0, 65504.0), 1.0);
}
