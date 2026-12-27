// SPDX-License-Identifier: MIT
// Group 2 shaders: Exact WickedEngine v0.72.156 vertex pulling:
//   - R16G16B16A16_UNORM positions (both baked into 3x4 inst.transform AND
//     explicit AABB unpack lerp(aabb_min, aabb_max, pos))
//   - R32G32B32A32_FLOAT positions
//   - 16-bit indices (IA R16_UINT + bindless Buffer<uint> R16_UINT + ib_reorder)
//   - StructuredBuffer<ShaderMeshInstance> (256B), StructuredBuffer<ShaderGeometry> (128B),
//     StructuredBuffer<ShaderMeshlet> (16B), ByteAddressBuffer.Load<ShaderMeshInstancePointer>
//   - 3x4 matrices (ShaderTransform::GetMatrix() & GetMatrixAdjoint())
//   - Prepass writing R32_UINT packed PrimitiveID + Compute visibility/meshlet shade pass
//     with ray-triangle barycentrics and QuadReadAcrossX / QuadReadAcrossY derivatives.

#define half  min16float
#define half2 min16float2
#define half3 min16float3
#define half4 min16float4

#define WK_VP_RS \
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
		"SRV(t0, space=200, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=201, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE), " \
		"SRV(t0, space=202, offset=0, numDescriptors=unbounded, flags=DESCRIPTORS_VOLATILE | DATA_VOLATILE)" \
	"), " \
	"StaticSampler(s100, addressU=TEXTURE_ADDRESS_CLAMP, addressV=TEXTURE_ADDRESS_CLAMP, addressW=TEXTURE_ADDRESS_CLAMP, filter=FILTER_MIN_MAG_MIP_LINEAR)"

static const uint MESHLET_TRIANGLE_COUNT = 124u;

cbuffer ObjectPush : register(b999)
{
	uint geometryIndex;
	uint materialIndex_sampler;
	int  instances;
	uint instance_offset;
	uint extra0;
	uint extra1;
	uint extra2;
	uint extra3;
	uint extra4;
	uint extra5;
	uint extra6;
	uint extra7;
};

cbuffer SceneCB : register(b0)
{
	int  s_instancebuffer;
	int  s_geometrybuffer;
	int  s_meshletbuffer;
	int  s_primid_tex;
	uint s_instanceCount;
	uint s_geometryCount;
	uint s_width;
	uint s_height;
};

cbuffer CameraCB : register(b1)
{
	float4x4 c_vp;
	float4x4 c_inv_vp;
	float4   c_clip_plane;
	float4   c_cam_pos;
};

cbuffer LightCB : register(b2)
{
	float4 l_sun_dir;
	float4 l_sun_col;
};

// Exact WickedEngine 3x4 transform (ShaderInterop_Renderer.h)
struct ShaderTransform
{
	float4 mat0;
	float4 mat1;
	float4 mat2;

	float4x4 GetMatrix()
	{
		return float4x4(
			mat0.x, mat0.y, mat0.z, mat0.w,
			mat1.x, mat1.y, mat1.z, mat1.w,
			mat2.x, mat2.y, mat2.z, mat2.w,
			0.0, 0.0, 0.0, 1.0
		);
	}

	float3x3 GetMatrixAdjoint()
	{
		float4x4 m = GetMatrix();
		return float3x3(
			cross(m[1].xyz, m[2].xyz),
			cross(m[2].xyz, m[0].xyz),
			cross(m[0].xyz, m[1].xyz)
		);
	}
};

// Exact WickedEngine ShaderGeometry (128 bytes)
struct ShaderGeometry
{
	int  ib;
	int  vb_pos_wind;
	int  vb_uvs;
	int  vb_nor;

	int  vb_tan;
	int  vb_col;
	int  vb_atl;
	int  vb_pre;

	uint materialIndex;
	uint meshletOffset;
	uint meshletCount;
	int  impostorSliceOffset;

	float3 aabb_min;
	uint   flags; // bit0: explicit shader AABB unpack (lerp aabb_min..aabb_max) + transformRaw
	float3 aabb_max;
	float  tessellation_factor;

	float2 uv_range_min;
	float2 uv_range_max;

	uint indexOffset;
	uint indexCount;
	int  vb_clu;
	int  vb_bou;

	int  ib_reorder;
	int  vb_lod;
	int  padding1;
	int  padding2;
};

// Exact WickedEngine ShaderMeshInstance (256 bytes)
struct ShaderMeshInstance
{
	uint2 uid; // 64-bit uid as uint2 for clean C/HLSL match
	uint  flags;
	uint  layerMask;

	uint meshletOffset;
	uint geometryOffset;
	uint geometryCount;
	uint baseGeometryOffset;

	uint2 rimHighlight;
	uint  baseGeometryCount;
	float fadeDistance;

	uint2 color; // packed half4
	uint2 emissive;

	int  vb_ao;
	int  vb_wetmap;
	int  lightmap;
	uint alphaTest_size;

	float3 center;
	float  radius;

	ShaderTransform transform;     // baked UNORM->AABB->world or world 3x4
	ShaderTransform transformPrev;
	ShaderTransform transformRaw;  // pure world 3x4 (for normals & explicit AABB mode)

	float3 padding;
	uint   meshletCount;

	half4 GetColor()
	{
		return half4(
			(half)f16tof32(color.x),
			(half)f16tof32(color.x >> 16u),
			(half)f16tof32(color.y),
			(half)f16tof32(color.y >> 16u)
		);
	}
};

struct ShaderMeshlet
{
	uint instanceIndex;
	uint geometryIndex;
	uint primitiveOffset;
	uint materialIndex_shaderType;
};

struct ShaderMeshInstancePointer
{
	uint data;
	uint GetInstanceIndex() { return data & 0xFFFFFFu; }
	half GetDither()        { return half((data >> 28u) & 0xFu) / 15.0; }
};

RWTexture2D<float4> u_out0 : register(u0);
RWByteAddressBuffer u_dbg  : register(u1);

ByteAddressBuffer                    bindless_buffers[]        : register(t0, space3);
Buffer<uint>                         bindless_buffers_uint[]   : register(t0, space4);
Buffer<float4>                       bindless_buffers_float4[] : register(t0, space11);
Texture2D<uint>                      bindless_textures_uint[]  : register(t0, space22);
StructuredBuffer<ShaderMeshInstance> bindless_inst[]           : register(t0, space200);
StructuredBuffer<ShaderGeometry>     bindless_geom[]           : register(t0, space201);
StructuredBuffer<ShaderMeshlet>      bindless_meshlets[]       : register(t0, space202);

static uint pack_prim_id(in ShaderMeshInstance inst, in ShaderGeometry g, uint primIdx)
{
	uint meshletIdx = inst.meshletOffset + g.meshletOffset + primIdx / MESHLET_TRIANGLE_COUNT;
	meshletIdx = (meshletIdx + 1u) & (~0u >> 7u);
	uint localPrim = (primIdx % MESHLET_TRIANGLE_COUNT) & 0x7Fu;
	return (localPrim << 25u) | meshletIdx;
}

static float3 pull_world_pos(in ShaderGeometry g, in ShaderMeshInstance inst, uint v)
{
	float4 rawp = bindless_buffers_float4[NonUniformResourceIndex(max(0, g.vb_pos_wind))][v];
	if ((g.flags & 1u) != 0u) {
		float3 lp = lerp(g.aabb_min, g.aabb_max, rawp.xyz);
		return mul(inst.transformRaw.GetMatrix(), float4(lp, 1.0)).xyz;
	}
	return mul(inst.transform.GetMatrix(), float4(rawp.xyz, 1.0)).xyz;
}

static float3 pull_world_nor(in ShaderGeometry g, in ShaderMeshInstance inst, uint v)
{
	if (g.vb_nor < 0)
		return float3(0.0, 0.0, 1.0);
	float3 n = bindless_buffers_float4[NonUniformResourceIndex(max(0, g.vb_nor))][v].xyz;
	n = mul(inst.transformRaw.GetMatrixAdjoint(), n);
	return any(n) ? normalize(n) : float3(0.0, 0.0, 1.0);
}

static float2 pull_uv0(in ShaderGeometry g, uint v)
{
	if (g.vb_uvs < 0)
		return float2(0.0, 0.0);
	float4 ruv = bindless_buffers_float4[NonUniformResourceIndex(max(0, g.vb_uvs))][v];
	return lerp(g.uv_range_min, g.uv_range_max, ruv.xy);
}

static float3 shade_surface(float3 col, float3 n, float2 uv)
{
	float ndl = saturate(dot(normalize(n), normalize(l_sun_dir.xyz))) * 0.65 + 0.35;
	int cx = (int)floor(uv.x * 4.0);
	int cy = (int)floor(uv.y * 4.0);
	float chk = (((cx + cy) & 1) == 0) ? 1.0 : 0.72;
	return saturate(col * l_sun_col.rgb * ndl * chk);
}

struct FwdOut
{
	precise float4 pos : SV_Position;
	float4 col         : COLOR;
	float3 nor         : NORMAL;
	float2 uv          : TEXCOORD0;
	float  clip        : SV_ClipDistance0;
};

[RootSignature(WK_VP_RS)]
FwdOut vs_wk_exact_fwd(uint vid : SV_VertexID, uint iid : SV_InstanceID)
{
	ShaderGeometry g = bindless_geom[max(0, s_geometrybuffer)][geometryIndex];
	ShaderMeshInstancePointer poi;
	poi.data = 0u;
	if (instances >= 0)
		poi = bindless_buffers[max(0, instances)].Load<ShaderMeshInstancePointer>(instance_offset + iid * 4u);
	ShaderMeshInstance inst = bindless_inst[max(0, s_instancebuffer)][poi.GetInstanceIndex()];

	uint v = (g.ib_reorder >= 0) ? bindless_buffers_uint[max(0, g.ib_reorder)][vid] : vid;
	float3 wp = pull_world_pos(g, inst, v);
	float3 wn = pull_world_nor(g, inst, v);
	float2 uv = pull_uv0(g, v);

	FwdOut o;
	o.pos = mul(c_vp, float4(wp, 1.0));
	o.col = float4(inst.GetColor());
	o.nor = wn;
	o.uv = uv;
	o.clip = dot(float4(wp, 1.0), c_clip_plane);
	return o;
}

[RootSignature(WK_VP_RS)]
float4 ps_wk_exact_fwd(FwdOut i) : SV_Target
{
	return float4(shade_surface(i.col.rgb, i.nor, i.uv), 1.0);
}

// Exact WickedEngine prepass: provoking vertex packs PrimitiveID into uint output
struct PreOut
{
	precise float4 pos : SV_Position;
	nointerpolation uint primitiveID : PRIMITIVEID;
	float clip         : SV_ClipDistance0;
};

[RootSignature(WK_VP_RS)]
PreOut vs_wk_exact_prepass(uint vid : SV_VertexID, uint iid : SV_InstanceID)
{
	ShaderGeometry g = bindless_geom[max(0, s_geometrybuffer)][geometryIndex];
	ShaderMeshInstancePointer poi;
	poi.data = 0u;
	if (instances >= 0)
		poi = bindless_buffers[max(0, instances)].Load<ShaderMeshInstancePointer>(instance_offset + iid * 4u);
	ShaderMeshInstance inst = bindless_inst[max(0, s_instancebuffer)][poi.GetInstanceIndex()];

	uint v = (g.ib_reorder >= 0) ? bindless_buffers_uint[max(0, g.ib_reorder)][vid] : vid;
	float3 wp = pull_world_pos(g, inst, v);
	uint primIdx = (vid >= g.indexOffset / 3u) ? (vid - g.indexOffset / 3u) : 0u;

	PreOut o;
	o.pos = mul(c_vp, float4(wp, 1.0));
	o.primitiveID = pack_prim_id(inst, g, primIdx);
	o.clip = dot(float4(wp, 1.0), c_clip_plane);
	return o;
}

[RootSignature(WK_VP_RS)]
uint ps_wk_exact_prepass(PreOut i) : SV_Target
{
	return i.primitiveID;
}

// Visibility compute shade pass: unpacks PrimitiveID -> meshlet -> instance -> geometry ->
// pulls 3 vertices through Buffer<uint> (R16_UINT or R32_UINT) and Buffer<float4>
// (R16G16B16A16_UNORM or R32G32B32A32_FLOAT), computes barycentrics + quad derivatives.
static float2 compute_screen_bary(float2 p, float2 a, float2 b, float2 c)
{
	float2 v0 = b - a;
	float2 v1 = c - a;
	float2 v2 = p - a;
	float denom = v0.x * v1.y - v1.x * v0.y;
	if (abs(denom) < 1e-8)
		return float2(0.3333, 0.3333);
	float inv = 1.0 / denom;
	float u = (v2.x * v1.y - v1.x * v2.y) * inv;
	float v = (v0.x * v2.y - v2.x * v0.y) * inv;
	return float2(u, v);
}

static uint2 remap_lane_quads(uint gi)
{
	return uint2(((gi >> 1u) & 6u) | (gi & 1u), ((gi >> 3u) & 6u) | ((gi >> 1u) & 1u));
}

[RootSignature(WK_VP_RS)]
[numthreads(64, 1, 1)]
void cs_wk_exact_vis(uint3 Gid : SV_GroupID, uint gi : SV_GroupIndex)
{
	uint2 px = Gid.xy * 8u + remap_lane_quads(gi);
	bool in_bounds = (px.x < s_width && px.y < s_height);
	uint pid = in_bounds ? bindless_textures_uint[max(0, s_primid_tex)][px] : 0u;
	bool valid = false;
	float3 base_col = float3(0.0, 0.0, 0.0);
	float2 uv = float2(0.0, 0.0);

	if (pid != 0u) {
		uint meshletIdx = (pid & (~0u >> 7u)) - 1u;
		uint localPrim = (pid >> 25u) & 0x7Fu;
		ShaderMeshlet ml = bindless_meshlets[max(0, s_meshletbuffer)][meshletIdx];
		if (ml.instanceIndex < s_instanceCount && ml.geometryIndex < s_geometryCount) {
			ShaderMeshInstance inst = bindless_inst[max(0, s_instancebuffer)][ml.instanceIndex];
			ShaderGeometry g = bindless_geom[max(0, s_geometrybuffer)][ml.geometryIndex];

			uint primIdx = ml.primitiveOffset + localPrim;
			uint startIdx = primIdx * 3u + g.indexOffset;
			Buffer<uint> ib = bindless_buffers_uint[NonUniformResourceIndex(max(0, g.ib))];
			uint i0 = ib[startIdx + 0u];
			uint i1 = ib[startIdx + 1u];
			uint i2 = ib[startIdx + 2u];

			float3 p0 = pull_world_pos(g, inst, i0);
			float3 p1 = pull_world_pos(g, inst, i1);
			float3 p2 = pull_world_pos(g, inst, i2);

			float4 c0 = mul(c_vp, float4(p0, 1.0));
			float4 c1 = mul(c_vp, float4(p1, 1.0));
			float4 c2 = mul(c_vp, float4(p2, 1.0));
			float2 s0 = c0.xy / c0.w;
			float2 s1 = c1.xy / c1.w;
			float2 s2 = c2.xy / c2.w;

			float2 ndc = float2(((float)px.x + 0.5) / (float)s_width * 2.0 - 1.0,
					    1.0 - ((float)px.y + 0.5) / (float)s_height * 2.0);
			float2 b = compute_screen_bary(ndc, s0, s1, s2);
			float bw = 1.0 - b.x - b.y;

			float3 n0 = pull_world_nor(g, inst, i0);
			float3 n1 = pull_world_nor(g, inst, i1);
			float3 n2 = pull_world_nor(g, inst, i2);
			float3 n = normalize(n0 * bw + n1 * b.x + n2 * b.y);

			float2 uv0 = pull_uv0(g, i0);
			float2 uv1 = pull_uv0(g, i1);
			float2 uv2 = pull_uv0(g, i2);
			uv = uv0 * bw + uv1 * b.x + uv2 * b.y;

			base_col = shade_surface(float3(inst.GetColor().rgb), n, uv);
			valid = true;
		}
	}

	// Execute WickedEngine's QuadReadAcrossX/Y uniformly across all 4 lanes of the 2x2 quad
	float2 duvx = QuadReadAcrossX(uv) - uv;
	float2 duvy = QuadReadAcrossY(uv) - uv;
	float grad_mag = saturate(length(duvx) + length(duvy));

	if (valid) {
		float3 col = base_col;
		col.b = saturate(col.b * 0.92 + grad_mag * 0.08);
		u_out0[px] = float4(col, 1.0);
	}
}
