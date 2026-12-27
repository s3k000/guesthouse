// SPDX-License-Identifier: MIT
// Surgical repro shaders for WickedEngine v0.72.156 DX12 faults:
// 1) bindless_cmp_mix: bindless Texture2D<min16float4> SampleLevel + SampleCmpLevelZero
//    in the same unbounded SRV range (red sky / red clouds root cause).
// 2) pull_copyq_256m: 256 MiB Buffer<T> suballocation (R32_UINT, R16G16B16A16_UNORM,
//    R32G32B32A32_FLOAT) + 16-bit index buffer + Copy queue upload + full 58-range
//    WickedEngine root signature + SV_ClipDistance0.

#define half  min16float
#define half4 min16float4

#if __SHADER_TARGET_MAJOR >= 6 && __SHADER_TARGET_MINOR >= 6
#define WK_FULL_RS \
	"RootFlags(CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED | SAMPLER_HEAP_DIRECTLY_INDEXED), " \
	"RootConstants(num32BitConstants=12, b999), " \
	"CBV(b0), CBV(b1), CBV(b2), " \
	"DescriptorTable(" \
		"CBV(b3, numDescriptors=11, flags=DATA_STATIC_WHILE_SET_AT_EXECUTE), " \
		"SRV(t0, numDescriptors=16, flags=DESCRIPTORS_VOLATILE | DATA_STATIC_WHILE_SET_AT_EXECUTE), " \
		"UAV(u0, numDescriptors=16, flags=DESCRIPTORS_VOLATILE | DATA_STATIC_WHILE_SET_AT_EXECUTE)" \
	"), " \
	"StaticSampler(s100, addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP, addressW=TEXTURE_ADDRESS_CLAMP, filter=FILTER_MIN_MAG_MIP_LINEAR), " \
	"StaticSampler(s103, addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP, addressW=TEXTURE_ADDRESS_CLAMP, filter=FILTER_MIN_MAG_MIP_POINT), " \
	"StaticSampler(s109, addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP, addressW=TEXTURE_ADDRESS_CLAMP, filter=FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT, comparisonFunc=COMPARISON_GREATER_EQUAL)"
#else
#define WK_FULL_RS \
	"RootConstants(num32BitConstants=12, b999), " \
	"CBV(b0), CBV(b1), CBV(b2), " \
	"DescriptorTable(" \
		"CBV(b3, numDescriptors=11, flags=DATA_STATIC_WHILE_SET_AT_EXECUTE), " \
		"SRV(t0, numDescriptors=16, flags=DESCRIPTORS_VOLATILE | DATA_STATIC_WHILE_SET_AT_EXECUTE), " \
		"UAV(u0, numDescriptors=16, flags=DESCRIPTORS_VOLATILE | DATA_STATIC_WHILE_SET_AT_EXECUTE)" \
	"), " \
	"DescriptorTable(Sampler(s0, offset=0, numDescriptors=8, flags=DESCRIPTORS_VOLATILE)), " \
	"DescriptorTable(Sampler(s0, space=1, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE)), " \
	"DescriptorTable(" \
		"SRV(t0, space=2,  offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=3,  offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=4,  offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=5,  offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=6,  offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=7,  offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=8,  offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=9,  offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=10, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=11, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=12, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=13, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=14, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=15, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=16, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=17, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=18, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=19, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=20, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=21, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=22, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=23, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=24, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=25, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=26, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=27, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=28, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=29, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=30, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, space=100, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, space=101, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, space=102, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, space=103, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, space=104, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, space=105, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, space=106, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, space=107, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, space=108, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, space=109, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, space=110, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, space=111, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, space=112, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, space=113, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, space=114, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"UAV(u0, space=115, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=200, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=201, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=202, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=203, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=204, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=205, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=206, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=207, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=208, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=209, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=210, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=211, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=212, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE)" \
	"), " \
	"StaticSampler(s100, addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP, addressW=TEXTURE_ADDRESS_CLAMP, filter=FILTER_MIN_MAG_MIP_LINEAR), " \
	"StaticSampler(s103, addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP, addressW=TEXTURE_ADDRESS_CLAMP, filter=FILTER_MIN_MAG_MIP_POINT), " \
	"StaticSampler(s109, addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP, addressW=TEXTURE_ADDRESS_CLAMP, filter=FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT, comparisonFunc=COMPARISON_GREATER_EQUAL)"
#endif

cbuffer Push : register(b999)
{
	uint p0; // geomIdx / skyIdx
	uint p1; // instIdx / cmpIdx
	uint p2; // flags / doCmp
	uint p3; // rawIdx
	uint p4; // u32Idx
	uint p5; // f4Idx
	uint p6; // unormIdx
	uint p7; // extra
	uint p8;
	uint p9;
	uint p10;
	uint p11;
};

cbuffer FrameCB : register(b0)
{
	uint f_inst_buf;
	uint f_geom_buf;
	uint f_sky_tex;
	uint f_shadow_tex;
};

cbuffer CameraCB : register(b1)
{
	float4x4 c_vp;
	float4   c_clip_plane;
};

cbuffer ExtraCB : register(b2)
{
	float4 e_tint;
};

struct ShaderGeometry
{
	int  vb_pos_wind;
	int  ib_reorder;
	uint flags; // bit0: UNORM pos remap [0,1] -> [-1,1]
	uint prim_id;
};

struct ShaderMeshInstance
{
	float4 row0;
	float4 row1;
	float4 row2;
	float4 color;
};

RWTexture2D<float4> u_out0 : register(u0);
RWByteAddressBuffer u_rb   : register(u1);

SamplerState           s_lin_clamp : register(s100);
SamplerState           s_pt_clamp  : register(s103);
SamplerComparisonState s_cmp_ge    : register(s109);

#if __SHADER_TARGET_MAJOR >= 6 && __SHADER_TARGET_MINOR >= 6
static Texture2D<half4> get_h4(uint idx) { return ResourceDescriptorHeap[idx]; }
static Texture2D<float4> get_f4tex(uint idx) { return ResourceDescriptorHeap[idx]; }
#else
Texture2D<float4>                  bindless_textures[]         : register(t0, space2);
ByteAddressBuffer                  bindless_buffers[]          : register(t0, space3);
Buffer<uint>                       bindless_buffers_uint[]     : register(t0, space4);
Buffer<float4>                     bindless_buffers_float4[]   : register(t0, space11);
Texture2D<half4>                   bindless_textures_half4[]   : register(t0, space24);
StructuredBuffer<ShaderMeshInstance> bindless_inst[]           : register(t0, space200);
StructuredBuffer<ShaderGeometry>     bindless_geom[]           : register(t0, space201);
static Texture2D<half4> get_h4(uint idx) { return bindless_textures_half4[idx]; }
static Texture2D<float4> get_f4tex(uint idx) { return bindless_textures[idx]; }
#endif

struct FSOut
{
	float4 pos : SV_Position;
	float2 uv  : TEXCOORD0;
};

[RootSignature(WK_FULL_RS)]
FSOut vs_fs_tri(uint vid : SV_VertexID)
{
	static const float2 p[3] = { float2(-1, -1), float2(-1, 3), float2(3, -1) };
	FSOut o;
	o.pos = float4(p[vid], 0.0, 1.0);
	o.uv = p[vid] * 0.5 + 0.5;
	return o;
}

// Control: bindless Texture2D<half4> SampleLevel in PS with NO SampleCmp in shader
[RootSignature(WK_FULL_RS)]
float4 ps_bindless_h4_ctrl(FSOut i) : SV_Target
{
	float3 rgb = get_h4(f_sky_tex).SampleLevel(s_lin_clamp, i.uv, 0).rgb;
	return float4(rgb, 1.0);
}

// Repro: SAME bindless Texture2D<half4> range has both SampleLevel AND SampleCmpLevelZero
// (even under an untaken branch p2 != 0!). Reproduces WickedEngine red sky!
[RootSignature(WK_FULL_RS)]
float4 ps_bindless_h4_cmp_mix(FSOut i) : SV_Target
{
	float3 rgb = get_h4(f_sky_tex).SampleLevel(s_lin_clamp, i.uv, 0).rgb;
	[branch]
	if (p2 != 0u) {
		float sh = get_h4(f_shadow_tex).SampleCmpLevelZero(s_cmp_ge, i.uv, 0.5);
		rgb *= sh;
	}
	return float4(rgb, 1.0);
}

// Same bug in compute shader (reproduces WickedEngine red volumetric clouds!)
[RootSignature(WK_FULL_RS)]
[numthreads(8, 8, 1)]
void cs_bindless_h4_cmp_mix(uint3 DTid : SV_DispatchThreadID)
{
	if (DTid.x >= 32 || DTid.y >= 32)
		return;
	float2 uv = (float2(DTid.xy) + 0.5) / 32.0;
	float3 rgb = get_h4(f_sky_tex).SampleLevel(s_lin_clamp, uv, 0).rgb;
	[branch]
	if (p2 != 0u) {
		float sh = get_h4(f_shadow_tex).SampleCmpLevelZero(s_cmp_ge, uv, 0.5);
		rgb *= sh;
	}
	u_out0[DTid.xy] = float4(rgb, 0.5);
}

#if !(__SHADER_TARGET_MAJOR >= 6 && __SHADER_TARGET_MINOR >= 6)
// Repro 2: 256 MiB suballocated Buffer<T> + 16-bit index + Copy queue + SV_ClipDistance0
struct Pull256Out
{
	precise float4 pos : SV_Position;
	float4 col         : COLOR;
	nointerpolation uint prim_id : PRIMITIVEID;
	float clip         : SV_ClipDistance0;
};

[RootSignature(WK_FULL_RS)]
Pull256Out vs_pull_256m(uint vid : SV_VertexID, uint iid : SV_InstanceID)
{
	ShaderGeometry g = bindless_geom[f_geom_buf][p0];
	ShaderMeshInstance inst = bindless_inst[f_inst_buf][p1 + iid];
	uint v = (g.ib_reorder >= 0) ? bindless_buffers_uint[g.ib_reorder][vid] : vid;
	float4 rawp = bindless_buffers_float4[g.vb_pos_wind][v];
	float3 lp = ((g.flags & 1u) != 0u) ? (rawp.xyz * 2.0 - 1.0) : rawp.xyz;
	float4 wp = float4(
		dot(inst.row0, float4(lp, 1.0)),
		dot(inst.row1, float4(lp, 1.0)),
		dot(inst.row2, float4(lp, 1.0)),
		1.0
	);
	Pull256Out o;
	o.pos = mul(c_vp, wp);
	o.col = inst.color * e_tint;
	o.prim_id = g.prim_id;
	o.clip = dot(wp, c_clip_plane);
	return o;
}

[RootSignature(WK_FULL_RS)]
float4 ps_pull_256m(Pull256Out i) : SV_Target
{
	return i.col;
}

[RootSignature(WK_FULL_RS)]
uint ps_pull_256m_id(Pull256Out i) : SV_Target
{
	return i.prim_id;
}

// Direct compute probe of a 256 MiB suballocated buffer via ByteAddressBuffer, Buffer<uint>,
// Buffer<float4> (FLOAT32), and Buffer<float4> (R16G16B16A16_UNORM) at high FirstElement offsets.
[RootSignature(WK_FULL_RS)]
[numthreads(1, 1, 1)]
void cs_probe_256m(uint3 DTid : SV_DispatchThreadID)
{
	uint raw0 = bindless_buffers[p3].Load(0u);
	uint u32_0 = bindless_buffers_uint[p4][0u];
	float4 f4_0 = bindless_buffers_float4[p5][0u];
	float4 un_0 = bindless_buffers_float4[p6][0u];
	uint off = p7 * 48u;
	u_rb.Store(off + 0u, raw0);
	u_rb.Store(off + 4u, u32_0);
	u_rb.Store4(off + 8u, asuint(f4_0));
	u_rb.Store4(off + 24u, asuint(un_0));
}
#endif
