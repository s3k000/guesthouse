// SPDX-License-Identifier: MIT
// Group 2: wicked_vertex_pull
// Tests WickedEngine v0.72.156 vertex pulling exactly:
//   - R16G16B16A16_UNORM positions with baked AABB in 3x4 inst.transform AND explicit AABB unpack
//   - R32G32B32A32_FLOAT positions with 3x4 rotation/non-uniform-scale/translation matrices
//   - 16-bit indices (DXGI_FORMAT_R16_UINT IA index buffer, bindless Buffer<uint> R16_UINT, ib_reorder)
//   - StructuredBuffer<ShaderMeshInstance> (256B), StructuredBuffer<ShaderGeometry> (128B),
//     StructuredBuffer<ShaderMeshlet> (16B), ByteAddressBuffer.Load<ShaderMeshInstancePointer>
//   - GetMatrixAdjoint() normal transform (R8G8B8A8_SNORM and R16G16B16A16_SNORM) + quantized UVs
//   - Prepass (R32_UINT PrimitiveID + reversed-Z D32_FLOAT_S8X24_UINT) -> Compute visibility/meshlet
//     shade pass with barycentrics + QuadReadAcrossX/Y, both committed AND inside a 256 MiB placed pool.

#include "d3d12wicked.h"
#include "wicked/wicked_shaders.h"

struct wk_vp_transform {
	float mat0[4];
	float mat1[4];
	float mat2[4];
};

struct wk_vp_geom {
	int   ib;
	int   vb_pos_wind;
	int   vb_uvs;
	int   vb_nor;
	int   vb_tan;
	int   vb_col;
	int   vb_atl;
	int   vb_pre;
	UINT  materialIndex;
	UINT  meshletOffset;
	UINT  meshletCount;
	int   impostorSliceOffset;
	float aabb_min[3];
	UINT  flags;
	float aabb_max[3];
	float tessellation_factor;
	float uv_range_min[2];
	float uv_range_max[2];
	UINT  indexOffset;
	UINT  indexCount;
	int   vb_clu;
	int   vb_bou;
	int   ib_reorder;
	int   vb_lod;
	int   padding1;
	int   padding2;
};

struct wk_vp_inst {
	UINT  uid[2];
	UINT  flags;
	UINT  layerMask;
	UINT  meshletOffset;
	UINT  geometryOffset;
	UINT  geometryCount;
	UINT  baseGeometryOffset;
	UINT  rimHighlight[2];
	UINT  baseGeometryCount;
	float fadeDistance;
	UINT  color[2];
	UINT  emissive[2];
	int   vb_ao;
	int   vb_wetmap;
	int   lightmap;
	UINT  alphaTest_size;
	float center[3];
	float radius;
	struct wk_vp_transform transform;
	struct wk_vp_transform transformPrev;
	struct wk_vp_transform transformRaw;
	float padding[3];
	UINT  meshletCount;
};

struct wk_vp_meshlet {
	UINT instanceIndex;
	UINT geometryIndex;
	UINT primitiveOffset;
	UINT materialIndex_shaderType;
};

struct wk_vp_scene_cb {
	int  s_instancebuffer;
	int  s_geometrybuffer;
	int  s_meshletbuffer;
	int  s_primid_tex;
	UINT s_instanceCount;
	UINT s_geometryCount;
	UINT s_width;
	UINT s_height;
	UINT pad[56];
};

struct wk_vp_cam_cb {
	float vp[16];
	float inv_vp[16];
	float clip_plane[4];
	float cam_pos[4];
	UINT  pad[24];
};

struct wk_vp_light_cb {
	float sun_dir[4];
	float sun_col[4];
	UINT  pad[56];
};

_Static_assert(sizeof(struct wk_vp_geom) == 128, "ShaderGeometry must be 128 bytes");
_Static_assert(sizeof(struct wk_vp_inst) == 256, "ShaderMeshInstance must be 256 bytes");
_Static_assert(sizeof(struct wk_vp_meshlet) == 16, "ShaderMeshlet must be 16 bytes");

static void pack_half4_u32(float r, float g, float b, float a, UINT out[2])
{
	out[0] = (UINT)wk_f32_to_f16(r) | ((UINT)wk_f32_to_f16(g) << 16u);
	out[1] = (UINT)wk_f32_to_f16(b) | ((UINT)wk_f32_to_f16(a) << 16u);
}

/* Build 3x4 world transform: rotate Z by ang, scale (sx,sy,sz), translate (tx,ty,tz) */
static void make_xform_3x4(struct wk_vp_transform *t, float ang, float sx, float sy, float sz,
			   float tx, float ty, float tz)
{
	float ca = cosf(ang), sa = sinf(ang);

	t->mat0[0] = ca * sx;  t->mat0[1] = -sa * sy; t->mat0[2] = 0.0f; t->mat0[3] = tx;
	t->mat1[0] = sa * sx;  t->mat1[1] =  ca * sy; t->mat1[2] = 0.0f; t->mat1[3] = ty;
	t->mat2[0] = 0.0f;     t->mat2[1] =  0.0f;    t->mat2[2] = sz;   t->mat2[3] = tz;
}

/* Compose world 3x4 with AABB unpack (pos_local = aabb_min + u * (aabb_max - aabb_min)) */
static void make_xform_aabb_3x4(struct wk_vp_transform *out, const struct wk_vp_transform *w,
				const float amin[3], const float amax[3])
{
	float ex[3] = { amax[0] - amin[0], amax[1] - amin[1], amax[2] - amin[2] };
	const float *rows[3] = { w->mat0, w->mat1, w->mat2 };
	float *dst[3] = { out->mat0, out->mat1, out->mat2 };
	int i;

	for (i = 0; i < 3; i++) {
		dst[i][0] = rows[i][0] * ex[0];
		dst[i][1] = rows[i][1] * ex[1];
		dst[i][2] = rows[i][2] * ex[2];
		dst[i][3] = rows[i][0] * amin[0] + rows[i][1] * amin[1] + rows[i][2] * amin[2] + rows[i][3];
	}
}

static uint16_t q_u16(float v, float lo, float hi)
{
	float n = (hi > lo) ? ((v - lo) / (hi - lo)) : 0.0f;
	if (n < 0.0f) n = 0.0f;
	if (n > 1.0f) n = 1.0f;
	return (uint16_t)(n * 65535.0f + 0.5f);
}

static int8_t q_s8(float v)
{
	int iv = (int)floorf(v * 127.0f + 0.5f);
	if (iv < -127) iv = -127;
	if (iv > 127) iv = 127;
	return (int8_t)iv;
}

static int16_t q_s16(float v)
{
	int iv = (int)floorf(v * 32767.0f + 0.5f);
	if (iv < -32767) iv = -32767;
	if (iv > 32767) iv = 32767;
	return (int16_t)iv;
}

static int vp_make_gfx_pso(struct wk_ctx *c, ID3D12RootSignature *rs,
			   const unsigned char *vs, size_t vs_sz,
			   const unsigned char *ps, size_t ps_sz,
			   DXGI_FORMAT rt_fmt, DXGI_FORMAT ds_fmt,
			   ID3D12PipelineState **out)
{
	D3D12_GRAPHICS_PIPELINE_STATE_DESC gd;

	memset(&gd, 0, sizeof(gd));
	gd.pRootSignature = rs;
	gd.VS.pShaderBytecode = vs; gd.VS.BytecodeLength = vs_sz;
	gd.PS.pShaderBytecode = ps; gd.PS.BytecodeLength = ps_sz;
	gd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	gd.SampleMask = UINT_MAX;
	gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	gd.DepthStencilState.DepthEnable = (ds_fmt != DXGI_FORMAT_UNKNOWN);
	gd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
	gd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
	gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	gd.NumRenderTargets = 1;
	gd.RTVFormats[0] = rt_fmt;
	gd.DSVFormat = ds_fmt;
	gd.SampleDesc.Count = 1;
	WK_CHECK("CreateGraphicsPipelineState(vpull)",
		 ID3D12Device_CreateGraphicsPipelineState(c->dev, &gd, &IID_ID3D12PipelineState, (void **)out));
	return 0;
}

int wk_case_wicked_vertex_pull(struct wk_ctx *c)
{
	/* Geometry: a 2-triangle quad (4 verts, 6 indices) in non-symmetric local AABB
	 * [-2.0, -1.5, 0.2] .. [+3.0, +2.5, 0.8], placed into 4 quadrants via 3x4 transforms.
	 *   Q0 (top-left):     Forward, R16G16B16A16_UNORM baked into 3x4 inst.transform,
	 *                      R16_UINT IA IB + R16_UINT ib_reorder, R8G8B8A8_SNORM normals, 2 instances.
	 *   Q1 (top-right):    Forward, inst A = R32G32B32A32_FLOAT + 3x4 rot/scale,
	 *                      inst B = R16G16B16A16_UNORM explicit shader AABB unpack (flags=1),
	 *                      R16G16B16A16_SNORM normals, non-zero StartIndexLocation in R16_UINT IB.
	 *   Q2 (bottom-left):  Prepass (R32_UINT PrimitiveID + D32S8 rev-Z) -> Compute visibility shade,
	 *                      R16G16B16A16_UNORM vertices + Buffer<uint> (DXGI_FORMAT_R16_UINT) IB + meshlet!
	 *   Q3 (bottom-right): Same Prepass -> Compute visibility shade, EXCEPT all VBs/IBs/ib_reorder live
	 *                      at >72 MiB inside a 256 MiB placed buffer with 64 KiB start & middle aliases! */
	const UINT64 POOL_SZ = 256ull * 1024ull * 1024ull;
	const UINT64 POOL_DATA_OFF = 72ull * 1024ull * 1024ull; /* past 64 MiB middle alias */
	const float amin[3] = { -2.0f, -1.5f, 0.2f };
	const float amax[3] = {  3.0f,  2.5f, 0.8f };
	const float uv_min[2] = { -0.5f, 0.25f };
	const float uv_max[2] = {  2.5f, 3.25f };
	/* 4 local quad corners inside [amin, amax] */
	static const float lpos[4][3] = {
		{ -1.5f, -1.0f, 0.5f },
		{  2.5f, -1.0f, 0.5f },
		{ -1.5f,  2.0f, 0.5f },
		{  2.5f,  2.0f, 0.5f },
	};
	static const float lnor[4][3] = {
		{ -0.35f, -0.25f, 0.90f },
		{  0.40f, -0.20f, 0.89f },
		{ -0.20f,  0.45f, 0.87f },
		{  0.30f,  0.35f, 0.88f },
	};
	static const float luv[4][2] = {
		{ 0.0f, 0.5f },
		{ 2.0f, 0.5f },
		{ 0.0f, 2.5f },
		{ 2.0f, 2.5f },
	};
	/* Non-trivial provoking-vertex index layout:
	 * For prepass, vertexID of triangle t's provoking vertex (first vertex of tri t) = t!
	 * Tri 0 uses IA indices (0, 2, 3), Tri 1 uses IA indices (1, 4, 5).
	 * ib_reorder maps vertexID 0..5 -> real vertex index { 0, 2, 1, 2, 1, 3 } so:
	 *   Tri 0 (v0=0->vert0, v1=2->vert1, v2=3->vert2), provoking vertexID = 0 -> primIdx = 0!
	 *   Tri 1 (v0=1->vert2, v1=4->vert1, v2=5->vert3), provoking vertexID = 1 -> primIdx = 1!
	 * And canonical IB (for compute visibility Buffer<uint> R16_UINT) has { 0, 1, 2, 2, 1, 3 }. */
	static const uint16_t ia_prov_ib[6] = { 0, 2, 3, 1, 4, 5 };
	static const uint16_t ib_reord16[6] = { 0, 2, 1, 2, 1, 3 };
	static const uint16_t canon_ib16[6] = { 0, 1, 2, 2, 1, 3 };

	ID3D12RootSignature *rs = NULL;
	ID3D12PipelineState *pso_fwd = NULL, *pso_pre = NULL, *pso_vis = NULL;
	ID3D12DescriptorHeap *heap = NULL, *smp_h = NULL, *rtv_h = NULL, *dsv_h = NULL;
	ID3D12Heap *pool_heap = NULL;
	ID3D12Resource *pool_buf = NULL, *alias_start = NULL, *alias_mid = NULL;
	ID3D12Resource *vb_un16 = NULL, *vb_f4 = NULL, *vb_uv = NULL, *vb_n8 = NULL, *vb_n16 = NULL;
	ID3D12Resource *ib_ia = NULL, *ib_canon = NULL, *ib_reord = NULL;
	ID3D12Resource *inst_buf = NULL, *geom_buf = NULL, *ml_buf = NULL, *poi_buf = NULL;
	ID3D12Resource *cb_scene = NULL, *cb_cam = NULL, *cb_light = NULL;
	ID3D12Resource *rt_out = NULL, *rt_prim = NULL, *ds_buf = NULL;
	ID3D12Resource *pool_up = NULL;
	ID3D12CommandAllocator *al = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	D3D12_CLEAR_VALUE cv_rt = { DXGI_FORMAT_R8G8B8A8_UNORM, { .Color = { 0.05f, 0.05f, 0.08f, 1.0f } } };
	D3D12_CLEAR_VALUE cv_pr = { DXGI_FORMAT_R32_UINT, { .Color = { 0.0f, 0.0f, 0.0f, 0.0f } } };
	D3D12_CLEAR_VALUE cv_ds = { DXGI_FORMAT_D32_FLOAT_S8X24_UINT, { .DepthStencil = { 0.0f, 0 } } };
	UINT *rgba = NULL;
	char path[MAX_PATH];
	int err = 1;

	if (wk_make_rs_from_blob(c, wk_vs_wk_exact_fwd, sizeof(wk_vs_wk_exact_fwd), &rs) ||
	    vp_make_gfx_pso(c, rs, wk_vs_wk_exact_fwd, sizeof(wk_vs_wk_exact_fwd),
			    wk_ps_wk_exact_fwd, sizeof(wk_ps_wk_exact_fwd),
			    DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, &pso_fwd) ||
	    vp_make_gfx_pso(c, rs, wk_vs_wk_exact_pre, sizeof(wk_vs_wk_exact_pre),
			    wk_ps_wk_exact_pre, sizeof(wk_ps_wk_exact_pre),
			    DXGI_FORMAT_R32_UINT, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, &pso_pre) ||
	    wk_make_cs_pso(c, rs, wk_cs_wk_exact_vis, sizeof(wk_cs_wk_exact_vis), &pso_vis) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 128, TRUE, &heap) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 16, TRUE, &smp_h) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, FALSE, &rtv_h) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, FALSE, &dsv_h) ||
	    wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM,
		     D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		     D3D12_RESOURCE_STATE_RENDER_TARGET, &cv_rt, &rt_out) ||
	    wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R32_UINT,
		     D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv_pr, &rt_prim) ||
	    wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R32G8X24_TYPELESS,
		     D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv_ds, &ds_buf))
		goto out;

	/* Build committed vertex/index buffers */
	{
		uint16_t pos_u16[4 * 4];
		float pos_f32[4 * 4];
		uint16_t uv_u16[4 * 4];
		int8_t nor_s8[4 * 4];
		int16_t nor_s16[4 * 4];
		uint16_t ia_ib_padded[32];
		unsigned char pool_chunk[4096];
		int i;

		for (i = 0; i < 4; i++) {
			pos_u16[i * 4 + 0] = q_u16(lpos[i][0], amin[0], amax[0]);
			pos_u16[i * 4 + 1] = q_u16(lpos[i][1], amin[1], amax[1]);
			pos_u16[i * 4 + 2] = q_u16(lpos[i][2], amin[2], amax[2]);
			pos_u16[i * 4 + 3] = 0u;

			pos_f32[i * 4 + 0] = lpos[i][0];
			pos_f32[i * 4 + 1] = lpos[i][1];
			pos_f32[i * 4 + 2] = lpos[i][2];
			pos_f32[i * 4 + 3] = 1.0f;

			uv_u16[i * 4 + 0] = q_u16(luv[i][0], uv_min[0], uv_max[0]);
			uv_u16[i * 4 + 1] = q_u16(luv[i][1], uv_min[1], uv_max[1]);
			uv_u16[i * 4 + 2] = uv_u16[i * 4 + 0];
			uv_u16[i * 4 + 3] = uv_u16[i * 4 + 1];

			nor_s8[i * 4 + 0] = q_s8(lnor[i][0]);
			nor_s8[i * 4 + 1] = q_s8(lnor[i][1]);
			nor_s8[i * 4 + 2] = q_s8(lnor[i][2]);
			nor_s8[i * 4 + 3] = 0;

			nor_s16[i * 4 + 0] = q_s16(lnor[i][0]);
			nor_s16[i * 4 + 1] = q_s16(lnor[i][1]);
			nor_s16[i * 4 + 2] = q_s16(lnor[i][2]);
			nor_s16[i * 4 + 3] = 0;
		}
		/* IA IB has provoking indices at [0..5] and canonical indices at [12..17] (non-zero StartIndexLocation) */
		memset(ia_ib_padded, 0, sizeof(ia_ib_padded));
		memcpy(&ia_ib_padded[0], ia_prov_ib, sizeof(ia_prov_ib));
		memcpy(&ia_ib_padded[12], canon_ib16, sizeof(canon_ib16));

		/* Pack Q3 data into pool_chunk (copied to 256 MiB placed pool at +72 MiB):
		 *   +0x000: pos_u16 (32 B)
		 *   +0x100: pos_f32 (64 B)
		 *   +0x200: uv_u16  (32 B)
		 *   +0x300: nor_s16 (32 B)
		 *   +0x400: ia_prov_ib (12 B)
		 *   +0x500: ib_reord16 (12 B)
		 *   +0x600: canon_ib16 (12 B) */
		memset(pool_chunk, 0, sizeof(pool_chunk));
		memcpy(pool_chunk + 0x000, pos_u16, sizeof(pos_u16));
		memcpy(pool_chunk + 0x100, pos_f32, sizeof(pos_f32));
		memcpy(pool_chunk + 0x200, uv_u16, sizeof(uv_u16));
		memcpy(pool_chunk + 0x300, nor_s16, sizeof(nor_s16));
		memcpy(pool_chunk + 0x400, ia_prov_ib, sizeof(ia_prov_ib));
		memcpy(pool_chunk + 0x500, ib_reord16, sizeof(ib_reord16));
		memcpy(pool_chunk + 0x600, canon_ib16, sizeof(canon_ib16));

		if (wk_upload_buf(c, pos_u16, sizeof(pos_u16), &vb_un16) ||
		    wk_upload_buf(c, pos_f32, sizeof(pos_f32), &vb_f4) ||
		    wk_upload_buf(c, uv_u16, sizeof(uv_u16), &vb_uv) ||
		    wk_upload_buf(c, nor_s8, sizeof(nor_s8), &vb_n8) ||
		    wk_upload_buf(c, nor_s16, sizeof(nor_s16), &vb_n16) ||
		    wk_upload_buf(c, ia_ib_padded, sizeof(ia_ib_padded), &ib_ia) ||
		    wk_upload_buf(c, canon_ib16, sizeof(canon_ib16), &ib_canon) ||
		    wk_upload_buf(c, ib_reord16, sizeof(ib_reord16), &ib_reord) ||
		    wk_upload_buf(c, pool_chunk, sizeof(pool_chunk), &pool_up))
			goto out;
	}

	/* Create 256 MiB placed buffer pool + 64 KiB start & middle aliases for Q3 */
	{
		D3D12_HEAP_DESC hd;
		D3D12_RESOURCE_DESC rd;

		memset(&hd, 0, sizeof(hd));
		hd.SizeInBytes = POOL_SZ;
		hd.Properties = wk_def_heap;
		hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
		hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
		WK_CHECK("CreateHeap(vp_pool_256M)",
			 ID3D12Device_CreateHeap(c->dev, &hd, &IID_ID3D12Heap, (void **)&pool_heap));

		memset(&rd, 0, sizeof(rd));
		rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		rd.Width = POOL_SZ; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
		rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		WK_CHECK("CreatePlacedResource(vp_pool)",
			 ID3D12Device_CreatePlacedResource(c->dev, pool_heap, 0, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
							   NULL, &IID_ID3D12Resource, (void **)&pool_buf));
		rd.Width = 65536ull;
		WK_CHECK("CreatePlacedResource(vp_alias0)",
			 ID3D12Device_CreatePlacedResource(c->dev, pool_heap, 0, &rd, D3D12_RESOURCE_STATE_COMMON,
							   NULL, &IID_ID3D12Resource, (void **)&alias_start));
		WK_CHECK("CreatePlacedResource(vp_alias64M)",
			 ID3D12Device_CreatePlacedResource(c->dev, pool_heap, 64ull * 1024ull * 1024ull, &rd,
							   D3D12_RESOURCE_STATE_COMMON, NULL, &IID_ID3D12Resource, (void **)&alias_mid));
	}

	/* Descriptor layout in bindless heap:
	 *   slot 27: u_out0 (UAV, bound in table 0 at u0 -> slot 27 = 0 + 11 CBV + 16 SRV)
	 *   slot 48: inst_buf   (StructuredBuffer<ShaderMeshInstance>, space200)
	 *   slot 49: geom_buf   (StructuredBuffer<ShaderGeometry>, space201)
	 *   slot 50: ml_buf     (StructuredBuffer<ShaderMeshlet>, space202)
	 *   slot 51: poi_buf    (ByteAddressBuffer, space3)
	 *   slot 52: rt_prim    (Texture2D<uint>, space22)
	 *   slot 53: vb_un16    (Buffer<float4> R16G16B16A16_UNORM)
	 *   slot 54: vb_f4      (Buffer<float4> R32G32B32A32_FLOAT)
	 *   slot 55: vb_uv      (Buffer<float4> R16G16B16A16_UNORM)
	 *   slot 56: vb_n8      (Buffer<float4> R8G8B8A8_SNORM)
	 *   slot 57: vb_n16     (Buffer<float4> R16G16B16A16_SNORM)
	 *   slot 58: ib_reord   (Buffer<uint>   R16_UINT)
	 *   slot 59: ib_canon   (Buffer<uint>   R16_UINT)
	 *   slot 60: pool_un16  (Buffer<float4> R16G16B16A16_UNORM @ 72M+0x000)
	 *   slot 61: pool_f4    (Buffer<float4> R32G32B32A32_FLOAT @ 72M+0x100)
	 *   slot 62: pool_uv    (Buffer<float4> R16G16B16A16_UNORM @ 72M+0x200)
	 *   slot 63: pool_n16   (Buffer<float4> R16G16B16A16_SNORM @ 72M+0x300)
	 *   slot 64: pool_reord (Buffer<uint>   R16_UINT           @ 72M+0x500)
	 *   slot 65: pool_canon (Buffer<uint>   R16_UINT           @ 72M+0x600) */
	{
		struct wk_vp_geom geoms[6];
		struct wk_vp_inst insts[6];
		struct wk_vp_meshlet mls[4];
		UINT pois[6];
		struct wk_vp_scene_cb scb;
		struct wk_vp_cam_cb ccb;
		struct wk_vp_light_cb lcb;
		int i;

		memset(geoms, 0, sizeof(geoms));
		memset(insts, 0, sizeof(insts));
		memset(mls, 0, sizeof(mls));

		for (i = 0; i < 6; i++) {
			geoms[i].ib = -1; geoms[i].vb_pos_wind = -1; geoms[i].vb_uvs = -1; geoms[i].vb_nor = -1;
			geoms[i].vb_tan = -1; geoms[i].vb_col = -1; geoms[i].vb_atl = -1; geoms[i].vb_pre = -1;
			geoms[i].impostorSliceOffset = -1; geoms[i].vb_clu = -1; geoms[i].vb_bou = -1;
			geoms[i].ib_reorder = -1; geoms[i].vb_lod = -1;
			memcpy(geoms[i].aabb_min, amin, sizeof(amin));
			memcpy(geoms[i].aabb_max, amax, sizeof(amax));
			memcpy(geoms[i].uv_range_min, uv_min, sizeof(uv_min));
			memcpy(geoms[i].uv_range_max, uv_max, sizeof(uv_max));
			geoms[i].indexCount = 6u;
			geoms[i].meshletCount = 1u;
			insts[i].uid[0] = (UINT)(i + 1);
			insts[i].layerMask = 0xFFFFFFFFu;
			insts[i].vb_ao = -1; insts[i].vb_wetmap = -1; insts[i].lightmap = -1;
			pois[i] = (UINT)i; /* instanceIndex = i */
		}

		/* Geom 0 (Q0): R16G16B16A16_UNORM baked in 3x4 inst.transform + R16_UINT ib_reorder + R8G8B8A8_SNORM */
		geoms[0].vb_pos_wind = 53; geoms[0].vb_uvs = 55; geoms[0].vb_nor = 56; geoms[0].ib_reorder = 58;
		geoms[0].flags = 0u;
		/* Geom 1 (Q1a): R32G32B32A32_FLOAT + R16G16B16A16_SNORM + canonical IB (no ib_reorder) */
		geoms[1].vb_pos_wind = 54; geoms[1].vb_uvs = 55; geoms[1].vb_nor = 57; geoms[1].ib_reorder = -1;
		geoms[1].flags = 0u;
		/* Geom 2 (Q1b): R16G16B16A16_UNORM explicit shader AABB unpack (flags=1) + R16G16B16A16_SNORM */
		geoms[2].vb_pos_wind = 53; geoms[2].vb_uvs = 55; geoms[2].vb_nor = 57; geoms[2].ib_reorder = -1;
		geoms[2].flags = 1u;
		/* Geom 3 (Q2): Prepass + Compute Vis, R16G16B16A16_UNORM + Buffer<uint> R16_UINT IB + ib_reorder */
		geoms[3].vb_pos_wind = 53; geoms[3].vb_uvs = 55; geoms[3].vb_nor = 56;
		geoms[3].ib = 59; geoms[3].ib_reorder = 58; geoms[3].flags = 0u;
		/* Geom 4 (Q3a): 256M pool @72M, R16G16B16A16_UNORM + Buffer<uint> R16_UINT IB + ib_reorder */
		geoms[4].vb_pos_wind = 60; geoms[4].vb_uvs = 62; geoms[4].vb_nor = 63;
		geoms[4].ib = 65; geoms[4].ib_reorder = 64; geoms[4].flags = 0u;
		/* Geom 5 (Q3b): 256M pool @72M, R32G32B32A32_FLOAT + Buffer<uint> R16_UINT IB + ib_reorder */
		geoms[5].vb_pos_wind = 61; geoms[5].vb_uvs = 62; geoms[5].vb_nor = 63;
		geoms[5].ib = 65; geoms[5].ib_reorder = 64; geoms[5].flags = 0u;

		/* Inst 0 & 1 -> Q0 (top-left: x in [-0.95..-0.05], y in [0.05..0.95]) */
		make_xform_3x4(&insts[0].transformRaw, 0.15f, 0.17f, 0.22f, 0.5f, -0.58f, 0.42f, 0.25f);
		make_xform_aabb_3x4(&insts[0].transform, &insts[0].transformRaw, amin, amax);
		pack_half4_u32(0.95f, 0.22f, 0.22f, 1.0f, insts[0].color);

		make_xform_3x4(&insts[1].transformRaw, -0.35f, 0.12f, 0.16f, 0.5f, -0.35f, 0.62f, 0.50f);
		make_xform_aabb_3x4(&insts[1].transform, &insts[1].transformRaw, amin, amax);
		pack_half4_u32(0.95f, 0.78f, 0.20f, 1.0f, insts[1].color);

		/* Inst 2 & 3 -> Q1 (top-right: x in [0.05..0.95], y in [0.05..0.95]) */
		make_xform_3x4(&insts[2].transformRaw, 0.25f, 0.16f, 0.20f, 0.5f, 0.42f, 0.42f, 0.25f);
		insts[2].transform = insts[2].transformRaw; /* R32F positions, pure world 3x4 */
		pack_half4_u32(0.20f, 0.90f, 0.30f, 1.0f, insts[2].color);

		make_xform_3x4(&insts[3].transformRaw, -0.20f, 0.12f, 0.16f, 0.5f, 0.62f, 0.62f, 0.50f);
		insts[3].transform = insts[3].transformRaw; /* explicit AABB unpack uses transformRaw */
		pack_half4_u32(0.20f, 0.85f, 0.88f, 1.0f, insts[3].color);

		/* Inst 4 -> Q2 (bottom-left: x in [-0.95..-0.05], y in [-0.95..-0.05]) */
		make_xform_3x4(&insts[4].transformRaw, 0.18f, 0.18f, 0.24f, 0.5f, -0.50f, -0.52f, 0.40f);
		make_xform_aabb_3x4(&insts[4].transform, &insts[4].transformRaw, amin, amax);
		pack_half4_u32(0.28f, 0.48f, 0.96f, 1.0f, insts[4].color);
		insts[4].meshletOffset = 0u; insts[4].geometryOffset = 3u;
		mls[0] = (struct wk_vp_meshlet){ 4u, 3u, 0u, 0u };

		/* Inst 5 -> Q3a (bottom-right) UNORM16 from 256M pool @72M */
		make_xform_3x4(&insts[5].transformRaw, -0.22f, 0.18f, 0.22f, 0.5f, 0.50f, -0.50f, 0.40f);
		make_xform_aabb_3x4(&insts[5].transform, &insts[5].transformRaw, amin, amax);
		pack_half4_u32(0.92f, 0.32f, 0.86f, 1.0f, insts[5].color);
		insts[5].meshletOffset = 1u; insts[5].geometryOffset = 4u;
		mls[1] = (struct wk_vp_meshlet){ 5u, 4u, 0u, 0u };
		/* Extra R32F pool geom (geom 5, meshletOffset=1 -> meshlet 2) overlaid at higher Z in Q3 */
		geoms[5].meshletOffset = 1u;
		mls[2] = (struct wk_vp_meshlet){ 5u, 5u, 0u, 0u };

		memset(&scb, 0, sizeof(scb));
		scb.s_instancebuffer = 48; scb.s_geometrybuffer = 49;
		scb.s_meshletbuffer = 50;  scb.s_primid_tex = 52;
		scb.s_instanceCount = 6u;  scb.s_geometryCount = 6u;
		scb.s_width = 64u;         scb.s_height = 64u;

		memset(&ccb, 0, sizeof(ccb));
		ccb.vp[0] = ccb.vp[5] = ccb.vp[10] = ccb.vp[15] = 1.0f;
		ccb.inv_vp[0] = ccb.inv_vp[5] = ccb.inv_vp[10] = ccb.inv_vp[15] = 1.0f;
		ccb.clip_plane[3] = 1.0f; /* dot(wp, clip_plane) = 1.0 > 0 */

		memset(&lcb, 0, sizeof(lcb));
		lcb.sun_dir[0] = 0.3f; lcb.sun_dir[1] = 0.4f; lcb.sun_dir[2] = 0.86f;
		lcb.sun_col[0] = 1.0f; lcb.sun_col[1] = 1.0f; lcb.sun_col[2] = 1.0f; lcb.sun_col[3] = 1.0f;

		if (wk_upload_buf(c, geoms, sizeof(geoms), &geom_buf) ||
		    wk_upload_buf(c, insts, sizeof(insts), &inst_buf) ||
		    wk_upload_buf(c, mls, sizeof(mls), &ml_buf) ||
		    wk_upload_buf(c, pois, sizeof(pois), &poi_buf) ||
		    wk_upload_buf(c, &scb, sizeof(scb), &cb_scene) ||
		    wk_upload_buf(c, &ccb, sizeof(ccb), &cb_cam) ||
		    wk_upload_buf(c, &lcb, sizeof(lcb), &cb_light))
			goto out;
	}

	/* Create RTV, DSV, UAV, and all bindless SRV descriptors */
	{
		D3D12_DEPTH_STENCIL_VIEW_DESC dsv;
		D3D12_UNORDERED_ACCESS_VIEW_DESC uv;
		D3D12_SHADER_RESOURCE_VIEW_DESC sv;
		D3D12_SAMPLER_DESC sd;

		ID3D12Device_CreateRenderTargetView(c->dev, rt_out, NULL, wk_cpu(rtv_h, c->inc_rtv, 0));
		ID3D12Device_CreateRenderTargetView(c->dev, rt_prim, NULL, wk_cpu(rtv_h, c->inc_rtv, 1));

		memset(&dsv, 0, sizeof(dsv));
		dsv.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
		dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
		ID3D12Device_CreateDepthStencilView(c->dev, ds_buf, &dsv, wk_cpu(dsv_h, c->inc_dsv, 0));

		/* Table 0 u0 = slot 27 (11 CBVs + 16 SRVs before UAVs) */
		memset(&uv, 0, sizeof(uv));
		uv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		ID3D12Device_CreateUnorderedAccessView(c->dev, rt_out, NULL, &uv, wk_cpu(heap, c->inc_srv, 27));

		memset(&sv, 0, sizeof(sv));
		sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;

		/* 48: inst_buf, 49: geom_buf, 50: ml_buf */
		sv.Format = DXGI_FORMAT_UNKNOWN;
		sv.Buffer.NumElements = 6; sv.Buffer.StructureByteStride = sizeof(struct wk_vp_inst);
		ID3D12Device_CreateShaderResourceView(c->dev, inst_buf, &sv, wk_cpu(heap, c->inc_srv, 48));
		sv.Buffer.NumElements = 6; sv.Buffer.StructureByteStride = sizeof(struct wk_vp_geom);
		ID3D12Device_CreateShaderResourceView(c->dev, geom_buf, &sv, wk_cpu(heap, c->inc_srv, 49));
		sv.Buffer.NumElements = 4; sv.Buffer.StructureByteStride = sizeof(struct wk_vp_meshlet);
		ID3D12Device_CreateShaderResourceView(c->dev, ml_buf, &sv, wk_cpu(heap, c->inc_srv, 50));

		/* 51: poi_buf (Raw ByteAddressBuffer) */
		sv.Format = DXGI_FORMAT_R32_TYPELESS;
		sv.Buffer.NumElements = 6; sv.Buffer.StructureByteStride = 0;
		sv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
		ID3D12Device_CreateShaderResourceView(c->dev, poi_buf, &sv, wk_cpu(heap, c->inc_srv, 51));
		sv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;

		/* 52: rt_prim (Texture2D<uint>) */
		memset(&sv, 0, sizeof(sv));
		sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		sv.Format = DXGI_FORMAT_R32_UINT;
		sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		sv.Texture2D.MipLevels = 1;
		ID3D12Device_CreateShaderResourceView(c->dev, rt_prim, &sv, wk_cpu(heap, c->inc_srv, 52));

		/* 53..59: committed typed vertex & index buffers */
		memset(&sv, 0, sizeof(sv));
		sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		sv.Buffer.NumElements = 4;
		sv.Format = DXGI_FORMAT_R16G16B16A16_UNORM;
		ID3D12Device_CreateShaderResourceView(c->dev, vb_un16, &sv, wk_cpu(heap, c->inc_srv, 53));
		sv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
		ID3D12Device_CreateShaderResourceView(c->dev, vb_f4, &sv, wk_cpu(heap, c->inc_srv, 54));
		sv.Format = DXGI_FORMAT_R16G16B16A16_UNORM;
		ID3D12Device_CreateShaderResourceView(c->dev, vb_uv, &sv, wk_cpu(heap, c->inc_srv, 55));
		sv.Format = DXGI_FORMAT_R8G8B8A8_SNORM;
		ID3D12Device_CreateShaderResourceView(c->dev, vb_n8, &sv, wk_cpu(heap, c->inc_srv, 56));
		sv.Format = DXGI_FORMAT_R16G16B16A16_SNORM;
		ID3D12Device_CreateShaderResourceView(c->dev, vb_n16, &sv, wk_cpu(heap, c->inc_srv, 57));
		sv.Buffer.NumElements = 6;
		sv.Format = DXGI_FORMAT_R16_UINT;
		ID3D12Device_CreateShaderResourceView(c->dev, ib_reord, &sv, wk_cpu(heap, c->inc_srv, 58));
		ID3D12Device_CreateShaderResourceView(c->dev, ib_canon, &sv, wk_cpu(heap, c->inc_srv, 59));

		/* 60..65: 256 MiB placed pool buffers at +72 MiB (past 64 MiB middle alias!) */
		sv.Buffer.NumElements = 4;
		sv.Format = DXGI_FORMAT_R16G16B16A16_UNORM;
		sv.Buffer.FirstElement = (POOL_DATA_OFF + 0x000u) / 8u;
		ID3D12Device_CreateShaderResourceView(c->dev, pool_buf, &sv, wk_cpu(heap, c->inc_srv, 60));
		sv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
		sv.Buffer.FirstElement = (POOL_DATA_OFF + 0x100u) / 16u;
		ID3D12Device_CreateShaderResourceView(c->dev, pool_buf, &sv, wk_cpu(heap, c->inc_srv, 61));
		sv.Format = DXGI_FORMAT_R16G16B16A16_UNORM;
		sv.Buffer.FirstElement = (POOL_DATA_OFF + 0x200u) / 8u;
		ID3D12Device_CreateShaderResourceView(c->dev, pool_buf, &sv, wk_cpu(heap, c->inc_srv, 62));
		sv.Format = DXGI_FORMAT_R16G16B16A16_SNORM;
		sv.Buffer.FirstElement = (POOL_DATA_OFF + 0x300u) / 8u;
		ID3D12Device_CreateShaderResourceView(c->dev, pool_buf, &sv, wk_cpu(heap, c->inc_srv, 63));
		sv.Buffer.NumElements = 6;
		sv.Format = DXGI_FORMAT_R16_UINT;
		sv.Buffer.FirstElement = (POOL_DATA_OFF + 0x500u) / 2u;
		ID3D12Device_CreateShaderResourceView(c->dev, pool_buf, &sv, wk_cpu(heap, c->inc_srv, 64));
		sv.Buffer.FirstElement = (POOL_DATA_OFF + 0x600u) / 2u;
		ID3D12Device_CreateShaderResourceView(c->dev, pool_buf, &sv, wk_cpu(heap, c->inc_srv, 65));

		memset(&sd, 0, sizeof(sd));
		sd.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
		sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
		ID3D12Device_CreateSampler(c->dev, &sd, wk_cpu(smp_h, c->inc_smp, 0));
	}

	if (wk_alloc_list(c, &al, &cl))
		goto out;
	{
		ID3D12DescriptorHeap *heaps[2] = { heap, smp_h };
		D3D12_VIEWPORT vp = { 0, 0, 64, 64, 0, 1 };
		D3D12_RECT sc = { 0, 0, 64, 64 };
		D3D12_CPU_DESCRIPTOR_HANDLE r_out = wk_cpu(rtv_h, c->inc_rtv, 0);
		D3D12_CPU_DESCRIPTOR_HANDLE r_pr  = wk_cpu(rtv_h, c->inc_rtv, 1);
		D3D12_CPU_DESCRIPTOR_HANDLE d0    = wk_cpu(dsv_h, c->inc_dsv, 0);
		D3D12_INDEX_BUFFER_VIEW ibv;
		UINT push[12] = { 0 };

		/* Upload Q3 data into 256 MiB placed pool at +72 MiB */
		ID3D12GraphicsCommandList4_CopyBufferRegion(cl, pool_buf, POOL_DATA_OFF, pool_up, 0, 4096);
		wk_barrier_tr(cl, pool_buf, D3D12_RESOURCE_STATE_COPY_DEST,
			      D3D12_RESOURCE_STATE_INDEX_BUFFER | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
			      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

		ID3D12GraphicsCommandList4_ClearRenderTargetView(cl, r_out, cv_rt.Color, 0, NULL);
		ID3D12GraphicsCommandList4_ClearRenderTargetView(cl, r_pr, cv_pr.Color, 0, NULL);
		ID3D12GraphicsCommandList4_ClearDepthStencilView(cl, d0, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL,
								 0.0f, 0, 0, NULL);

		ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 2, heaps);
		ID3D12GraphicsCommandList4_SetGraphicsRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_SetGraphicsRootConstantBufferView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(cb_scene));
		ID3D12GraphicsCommandList4_SetGraphicsRootConstantBufferView(cl, 2, ID3D12Resource_GetGPUVirtualAddress(cb_cam));
		ID3D12GraphicsCommandList4_SetGraphicsRootConstantBufferView(cl, 3, ID3D12Resource_GetGPUVirtualAddress(cb_light));
		ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 4, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 5, wk_gpu(smp_h, c->inc_smp, 0));
		ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 6, wk_gpu(smp_h, c->inc_smp, 0));
		ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 7, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_RSSetViewports(cl, 1, &vp);
		ID3D12GraphicsCommandList4_RSSetScissorRects(cl, 1, &sc);
		ID3D12GraphicsCommandList4_IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

		/* --- Forward pass for Q0 & Q1 --- */
		ID3D12GraphicsCommandList4_OMSetRenderTargets(cl, 1, &r_out, FALSE, &d0);
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_fwd);

		ibv.BufferLocation = ID3D12Resource_GetGPUVirtualAddress(ib_ia);
		ibv.SizeInBytes = 64u;
		ibv.Format = DXGI_FORMAT_R16_UINT;
		ID3D12GraphicsCommandList4_IASetIndexBuffer(cl, &ibv);

		/* Q0: 2 instances (inst 0 & 1), geom 0 (UNORM16 baked 3x4 + ib_reorder) */
		push[0] = 0u; push[1] = 0u; push[2] = 51u; push[3] = 0u;
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 12, push, 0);
		ID3D12GraphicsCommandList4_DrawIndexedInstanced(cl, 6, 2, 0u, 0, 0);

		/* Q1a: inst 2 (poi offset 8), geom 1 (R32F + StartIndexLocation=12) */
		push[0] = 1u; push[1] = 0u; push[2] = 51u; push[3] = 8u;
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 12, push, 0);
		ID3D12GraphicsCommandList4_DrawIndexedInstanced(cl, 6, 1, 12u, 0, 0);

		/* Q1b: inst 3 (poi offset 12), geom 2 (UNORM16 explicit shader AABB unpack + StartIndexLocation=12) */
		push[0] = 2u; push[1] = 0u; push[2] = 51u; push[3] = 12u;
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 12, push, 0);
		ID3D12GraphicsCommandList4_DrawIndexedInstanced(cl, 6, 1, 12u, 0, 0);

		/* --- Prepass for Q2 & Q3 (writes R32_UINT PrimitiveID + reversed-Z D32S8) --- */
		ID3D12GraphicsCommandList4_OMSetRenderTargets(cl, 1, &r_pr, FALSE, &d0);
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_pre);

		/* Q2: inst 4 (poi offset 16), geom 3 (committed R16_UINT provoking IB) */
		push[0] = 3u; push[1] = 0u; push[2] = 51u; push[3] = 16u;
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 12, push, 0);
		ID3D12GraphicsCommandList4_DrawIndexedInstanced(cl, 6, 1, 0u, 0, 0);

		/* Q3: inst 5 (poi offset 20), geom 4 (256M placed pool bound at base 0 with StartIndexLocation @ 72M+0x400!) */
		ibv.BufferLocation = ID3D12Resource_GetGPUVirtualAddress(pool_buf);
		ibv.SizeInBytes = (UINT)POOL_SZ;
		ibv.Format = DXGI_FORMAT_R16_UINT;
		ID3D12GraphicsCommandList4_IASetIndexBuffer(cl, &ibv);
		push[0] = 4u; push[1] = 0u; push[2] = 51u; push[3] = 20u;
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 12, push, 0);
		ID3D12GraphicsCommandList4_DrawIndexedInstanced(cl, 6, 1, (UINT)((POOL_DATA_OFF + 0x400u) / 2u), 0, 0);

		/* --- Compute Visibility / Meshlet Shade Pass (shades Q2 & Q3 into rt_out UAV) --- */
		wk_barrier_tr(cl, rt_prim, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		wk_barrier_tr(cl, rt_out, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_vis);
		ID3D12GraphicsCommandList4_SetComputeRootConstantBufferView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(cb_scene));
		ID3D12GraphicsCommandList4_SetComputeRootConstantBufferView(cl, 2, ID3D12Resource_GetGPUVirtualAddress(cb_cam));
		ID3D12GraphicsCommandList4_SetComputeRootConstantBufferView(cl, 3, ID3D12Resource_GetGPUVirtualAddress(cb_light));
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 4, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 5, wk_gpu(smp_h, c->inc_smp, 0));
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 6, wk_gpu(smp_h, c->inc_smp, 0));
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 7, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_Dispatch(cl, 8, 8, 1);
	}
	if (wk_run_list(c, cl, "wicked_vertex_pull"))
		goto out;

	rgba = (UINT *)malloc(64u * 64u * 4u);
	if (!rgba || wk_readback_tex2d_rgba8(c, rt_out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 64, 64, rgba))
		goto out;
	wk_out_path(c, "wicked_vertex_pull", "ppm", path, sizeof(path));
	wk_write_ppm(path, 64, 64, rgba);

	/* Verify each quadrant has strong expected dominant channel at its geometry center */
	{
		UINT q0 = rgba[16 * 64 + 16];  /* Q0 red UNORM16 baked 3x4 */
		UINT q1a = rgba[12 * 64 + 44]; /* Q1a green R32F */
		UINT q1b = rgba[8 * 64 + 52];  /* Q1b cyan UNORM16 explicit AABB */
		UINT q2 = rgba[46 * 64 + 18];  /* Q2 blue Prepass->Vis committed UNORM16+R16 IB */
		UINT q3 = rgba[45 * 64 + 50];  /* Q3 magenta Prepass->Vis 256M pool @72M */
		bool ok0 = (q0 & 255u) > 100u && ((q0 >> 16) & 255u) < 90u;
		bool ok1a = ((q1a >> 8) & 255u) > 100u && (q1a & 255u) < 90u && ((q1a >> 16) & 255u) < 100u;
		bool ok1b = ((q1b >> 8) & 255u) > 100u && ((q1b >> 16) & 255u) > 100u && (q1b & 255u) < 90u;
		bool ok2 = ((q2 >> 16) & 255u) > 100u && (q2 & 255u) < 90u;
		bool ok3 = (q3 & 255u) > 100u && ((q3 >> 16) & 255u) > 90u && ((q3 >> 8) & 255u) < 90u;

		printf("  [%s] Q0(fwd UNORM16 baked 3x4 + ib_reorder): rgb=(%u,%u,%u)\n",
		       ok0 ? "OK" : "DIFF", q0 & 255u, (q0 >> 8) & 255u, (q0 >> 16) & 255u);
		printf("  [%s] Q1a(fwd R32F + StartIdx=12):           rgb=(%u,%u,%u)\n",
		       ok1a ? "OK" : "DIFF", q1a & 255u, (q1a >> 8) & 255u, (q1a >> 16) & 255u);
		printf("  [%s] Q1b(fwd UNORM16 explicit AABB):        rgb=(%u,%u,%u)\n",
		       ok1b ? "OK" : "DIFF", q1b & 255u, (q1b >> 8) & 255u, (q1b >> 16) & 255u);
		printf("  [%s] Q2(vis-CS committed UNORM16 + R16 IB): rgb=(%u,%u,%u)\n",
		       ok2 ? "OK" : "DIFF", q2 & 255u, (q2 >> 8) & 255u, (q2 >> 16) & 255u);
		printf("  [%s] Q3(vis-CS 256M pool@72M + R16 IB):     rgb=(%u,%u,%u)\n",
		       ok3 ? "OK" : "DIFF", q3 & 255u, (q3 >> 8) & 255u, (q3 >> 16) & 255u);
		if (!ok0 || !ok1a || !ok1b || !ok2 || !ok3)
			goto out;
	}
	err = 0;
out:
	free(rgba);
	WK_RELEASE(cl); WK_RELEASE(al);
	WK_RELEASE(pool_up);
	WK_RELEASE(ds_buf); WK_RELEASE(rt_prim); WK_RELEASE(rt_out);
	WK_RELEASE(cb_light); WK_RELEASE(cb_cam); WK_RELEASE(cb_scene);
	WK_RELEASE(poi_buf); WK_RELEASE(ml_buf); WK_RELEASE(geom_buf); WK_RELEASE(inst_buf);
	WK_RELEASE(ib_reord); WK_RELEASE(ib_canon); WK_RELEASE(ib_ia);
	WK_RELEASE(vb_n16); WK_RELEASE(vb_n8); WK_RELEASE(vb_uv); WK_RELEASE(vb_f4); WK_RELEASE(vb_un16);
	WK_RELEASE(alias_mid); WK_RELEASE(alias_start); WK_RELEASE(pool_buf); WK_RELEASE(pool_heap);
	WK_RELEASE(dsv_h); WK_RELEASE(rtv_h); WK_RELEASE(smp_h); WK_RELEASE(heap);
	WK_RELEASE(pso_vis); WK_RELEASE(pso_pre); WK_RELEASE(pso_fwd); WK_RELEASE(rs);
	return err;
}
