// SPDX-License-Identifier: MIT
// Group 3: bindless_bc_cube_alias
// Tests:
//   - 24 bindless BC textures (BC1, BC1_SRGB, BC3, BC4, BC5, BC7, 4 each) with 6 mip levels
//     (32..1) sampled in PS and CS via both SampleLevel and SampleGrad (linear + aniso).
//   - Raw R32G32_UINT -> BC1_UNORM CopyTextureRegion (WickedEngine BlockCompress path).
//   - TextureCubeArray (2 cubes = 12 slices, 4 mips, R16G16B16A16_FLOAT) sampled via SampleLevel.
//   - TextureCube<half4> (6 slices, 4 mips, R11G11B10_FLOAT) rendered via slice RTVs and sampled.
//   - Placed texture aliasing over memory another texture used before (5 phases including
//     format/size changes, aliasing barriers, and Release() of the earlier aliased texture).

#include "d3d12wicked.h"
#include "wicked/wicked_shaders.h"

#define BC_TEX_COUNT 24u
#define BC_TEX_SZ    32u
#define BC_TEX_MIPS  6u

struct bc_info_cb {
	UINT idx[24];
	UINT pad[40];
};

/* Deterministic solid-color BC block encoders (100% exact on WARP and Metal) */
static uint16_t pack_rgb565(uint8_t r, uint8_t g, uint8_t b)
{
	uint16_t v = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
	return v ? v : 1u; /* ensure c0 > c1 (0) for 4-color opaque BC1 mode */
}

static void encode_bc1_solid(uint8_t r, uint8_t g, uint8_t b, uint8_t out[8])
{
	uint16_t c0 = pack_rgb565(r, g, b);
	out[0] = (uint8_t)(c0 & 0xFFu);
	out[1] = (uint8_t)(c0 >> 8);
	out[2] = 0; out[3] = 0; /* c1 = 0 < c0 -> index 0 selects c0 exact */
	out[4] = 0; out[5] = 0; out[6] = 0; out[7] = 0;
}

static void encode_bc3_solid(uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t out[16])
{
	out[0] = a ? a : 1u;
	out[1] = 0;
	memset(out + 2, 0, 6);
	encode_bc1_solid(r, g, b, out + 8);
}

static void encode_bc4_solid(uint8_t r, uint8_t out[8])
{
	out[0] = r ? r : 1u;
	out[1] = 0;
	memset(out + 2, 0, 6);
}

static void encode_bc5_solid(uint8_t r, uint8_t g, uint8_t out[16])
{
	encode_bc4_solid(r, out);
	encode_bc4_solid(g, out + 8);
}

static void set_bits_128(uint8_t dst[16], unsigned bitpos, unsigned nbits, unsigned val)
{
	unsigned i;
	for (i = 0; i < nbits; i++) {
		if ((val >> i) & 1u)
			dst[(bitpos + i) >> 3] |= (uint8_t)(1u << ((bitpos + i) & 7u));
	}
}

/* BC7 Mode 6: 7-bit mode (0x40), 8x7-bit RGBA endpoints, 2 P-bits (=0), 63 zero index bits.
 * Even 8-bit inputs decode bit-exact across WARP and Metal! */
static void encode_bc7_solid(uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t out[16])
{
	memset(out, 0, 16);
	set_bits_128(out,  0, 7, 0x40u);
	set_bits_128(out,  7, 7, r >> 1);
	set_bits_128(out, 14, 7, r >> 1);
	set_bits_128(out, 21, 7, g >> 1);
	set_bits_128(out, 28, 7, g >> 1);
	set_bits_128(out, 35, 7, b >> 1);
	set_bits_128(out, 42, 7, b >> 1);
	set_bits_128(out, 49, 7, a >> 1);
	set_bits_128(out, 56, 7, a >> 1);
	/* P0=0, P1=0, all 63 index bits = 0 -> exact ((c>>1)<<1) / 255 */
}

/* BC6H_UF16 Mode 11 (1-region, untransformed, 10-bit unsigned endpoints, all index=0) */
static void encode_bc6h_solid(uint16_t r10, uint16_t g10, uint16_t b10, uint8_t out[16])
{
	memset(out, 0, 16);
	set_bits_128(out,  0,  5, 0x03u);
	set_bits_128(out,  5, 10, r10); set_bits_128(out, 15, 10, g10); set_bits_128(out, 25, 10, b10);
	set_bits_128(out, 35, 10, r10); set_bits_128(out, 45, 10, g10); set_bits_128(out, 55, 10, b10);
}

static float bc6h_u10_to_f32(uint16_t v10)
{
	uint32_t unq = (v10 == 0u) ? 0u : ((v10 == 1023u) ? 65535u : (((uint32_t)v10 << 6) + 32u));
	uint16_t h = (uint16_t)((unq * 31u) >> 6);
	uint32_t exp = (h >> 10) & 31u, mant = h & 1023u;
	if (exp == 0u) return ldexpf((float)mant, -24);
	return ldexpf((float)(1024u + mant), (int)exp - 25);
}

/* Distinct per-(texture, mip) RGB colors so any mip-selection error is immediately obvious */
static void bc_mip_color(UINT k, UINT mip, uint8_t rgba_out[4])
{
	static const uint8_t mip_pal[6][3] = {
		{ 224,  48,  48 }, /* mip 0: red */
		{  48, 224,  48 }, /* mip 1: green */
		{  48,  80, 224 }, /* mip 2: blue */
		{ 224, 208,  48 }, /* mip 3: yellow */
		{  48, 208, 224 }, /* mip 4: cyan */
		{ 208,  48, 224 }, /* mip 5: magenta */
	};
	UINT shift = (k & 3u) * 16u;
	uint8_t r = (uint8_t)((mip_pal[mip % 6u][0] > shift) ? (mip_pal[mip % 6u][0] - shift) : 24u);
	uint8_t g = (uint8_t)((mip_pal[mip % 6u][1] + (shift >> 1) < 250u) ? (mip_pal[mip % 6u][1] + (shift >> 1)) : 248u);
	uint8_t b = mip_pal[mip % 6u][2];
	uint8_t a = (uint8_t)(120u + (k & 3u) * 40u);

	/* Round down to even for exact BC7 mode-6 parity */
	rgba_out[0] = (uint8_t)(r & ~1u);
	rgba_out[1] = (uint8_t)(g & ~1u);
	rgba_out[2] = (uint8_t)(b & ~1u);
	rgba_out[3] = (uint8_t)(a & ~1u);
}

static float srgb_to_lin(float c)
{
	if (c <= 0.04045f)
		return c / 12.92f;
	return powf((c + 0.055f) / 1.055f, 2.4f);
}

static void bc_expected_out(UINT k, UINT mip, float out[3])
{
	uint8_t q[4];
	UINT grp = k >> 2u;
	float r, g, b, a;

	bc_mip_color(k, mip, q);
	if (grp == 0u || grp == 1u || grp == 2u) {
		uint16_t c565 = pack_rgb565(q[0], q[1], q[2]);
		r = (float)((c565 >> 11) & 31u) / 31.0f;
		g = (float)((c565 >> 5)  & 63u) / 63.0f;
		b = (float)(c565 & 31u) / 31.0f;
		if (grp == 1u) {
			r = srgb_to_lin(r); g = srgb_to_lin(g); b = srgb_to_lin(b);
		}
		if (grp == 2u) {
			a = (float)q[3] / 255.0f;
			float sc = 0.25f + 0.75f * a;
			r *= sc; g *= sc; b *= sc;
		}
		out[0] = r; out[1] = g; out[2] = b;
	} else if (grp == 3u) {
		r = (float)q[0] / 255.0f;
		out[0] = r; out[1] = r * 0.5f; out[2] = 1.0f - r;
	} else if (grp == 4u) {
		out[0] = (float)q[0] / 255.0f;
		out[1] = (float)q[1] / 255.0f;
		out[2] = 0.5f;
	} else {
		out[0] = (float)q[0] / 255.0f;
		out[1] = (float)q[1] / 255.0f;
		out[2] = (float)q[2] / 255.0f;
	}
}

static int bc_upload_all_mips(struct wk_ctx *c, ID3D12Resource *tex, DXGI_FORMAT fmt, UINT k)
{
	UINT blk_bytes = (fmt == DXGI_FORMAT_BC1_UNORM || fmt == DXGI_FORMAT_BC1_UNORM_SRGB ||
			  fmt == DXGI_FORMAT_BC4_UNORM) ? 8u : 16u;
	ID3D12Resource *ups[BC_TEX_MIPS] = { 0 };
	ID3D12CommandAllocator *al = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	UINT m;
	int err = 1;

	if (wk_alloc_list(c, &al, &cl))
		goto out;

	for (m = 0; m < BC_TEX_MIPS; m++) {
		UINT mw = (BC_TEX_SZ >> m) ? (BC_TEX_SZ >> m) : 1u;
		UINT mh = mw;
		UINT fw = mw < 4u ? 4u : mw;
		UINT fh = mh < 4u ? 4u : mh;
		UINT bx = fw / 4u, by = fh / 4u;
		UINT pitch = (UINT)WK_ALIGN((UINT64)bx * blk_bytes, 256u);
		UINT64 total = (UINT64)pitch * by;
		uint8_t blk[16] = { 0 }, col[4];
		unsigned char *p = NULL;
		D3D12_RANGE rng = { 0, 0 };
		D3D12_TEXTURE_COPY_LOCATION sloc, dloc;
		UINT x, y;

		bc_mip_color(k, m, col);
		if (fmt == DXGI_FORMAT_BC1_UNORM || fmt == DXGI_FORMAT_BC1_UNORM_SRGB)
			encode_bc1_solid(col[0], col[1], col[2], blk);
		else if (fmt == DXGI_FORMAT_BC3_UNORM)
			encode_bc3_solid(col[0], col[1], col[2], col[3], blk);
		else if (fmt == DXGI_FORMAT_BC4_UNORM)
			encode_bc4_solid(col[0], blk);
		else if (fmt == DXGI_FORMAT_BC5_UNORM)
			encode_bc5_solid(col[0], col[1], blk);
		else
			encode_bc7_solid(col[0], col[1], col[2], col[3], blk);

		if (wk_buf(c, &wk_up_heap, total, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &ups[m]))
			goto out;
		if (FAILED(ID3D12Resource_Map(ups[m], 0, &rng, (void **)&p)))
			goto out;
		memset(p, 0, (size_t)total);
		for (y = 0; y < by; y++)
			for (x = 0; x < bx; x++)
				memcpy(p + (size_t)y * pitch + (size_t)x * blk_bytes, blk, blk_bytes);
		ID3D12Resource_Unmap(ups[m], 0, NULL);

		memset(&sloc, 0, sizeof(sloc));
		sloc.pResource = ups[m];
		sloc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		sloc.PlacedFootprint.Footprint.Format = fmt;
		sloc.PlacedFootprint.Footprint.Width = fw;
		sloc.PlacedFootprint.Footprint.Height = fh;
		sloc.PlacedFootprint.Footprint.Depth = 1;
		sloc.PlacedFootprint.Footprint.RowPitch = pitch;
		memset(&dloc, 0, sizeof(dloc));
		dloc.pResource = tex;
		dloc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		dloc.SubresourceIndex = m;
		ID3D12GraphicsCommandList4_CopyTextureRegion(cl, &dloc, 0, 0, 0, &sloc, NULL);
	}
	wk_barrier_tr(cl, tex, D3D12_RESOURCE_STATE_COPY_DEST,
		      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	if (wk_run_list(c, cl, "bc_up_mips"))
		goto out;
	err = 0;
out:
	WK_RELEASE(cl); WK_RELEASE(al);
	for (m = 0; m < BC_TEX_MIPS; m++)
		WK_RELEASE(ups[m]);
	return err;
}

static void cubearr_color(UINT cube, UINT face, UINT mip, float rgb[3])
{
	static const float base[6][3] = {
		{ 0.90f, 0.15f, 0.15f }, /* +X */
		{ 0.15f, 0.88f, 0.15f }, /* -X */
		{ 0.15f, 0.30f, 0.92f }, /* +Y */
		{ 0.90f, 0.85f, 0.15f }, /* -Y */
		{ 0.15f, 0.85f, 0.88f }, /* +Z */
		{ 0.88f, 0.18f, 0.85f }, /* -Z */
	};
	float ms = 1.0f - 0.22f * (float)mip;
	if (cube == 0u) {
		rgb[0] = base[face][0] * ms;
		rgb[1] = base[face][1] * ms;
		rgb[2] = base[face][2] * ms;
	} else {
		/* Cube 1 swaps R<->B and shifts green to distinguish slices 6..11 from 0..5 */
		rgb[0] = base[face][2] * ms;
		rgb[1] = (0.15f + 0.70f * (1.0f - base[face][1])) * ms;
		rgb[2] = base[face][0] * ms;
	}
}

static int bc_make_gfx_pso(struct wk_ctx *c, ID3D12RootSignature *rs,
			   const unsigned char *ps, size_t ps_sz, DXGI_FORMAT rt_fmt,
			   ID3D12PipelineState **out)
{
	D3D12_GRAPHICS_PIPELINE_STATE_DESC gd;

	memset(&gd, 0, sizeof(gd));
	gd.pRootSignature = rs;
	gd.VS.pShaderBytecode = wk_vs_bc_fs; gd.VS.BytecodeLength = sizeof(wk_vs_bc_fs);
	gd.PS.pShaderBytecode = ps; gd.PS.BytecodeLength = ps_sz;
	gd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	gd.SampleMask = UINT_MAX;
	gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	gd.NumRenderTargets = 1;
	gd.RTVFormats[0] = rt_fmt;
	gd.SampleDesc.Count = 1;
	WK_CHECK("CreateGraphicsPipelineState(bc)",
		 ID3D12Device_CreateGraphicsPipelineState(c->dev, &gd, &IID_ID3D12PipelineState, (void **)out));
	return 0;
}

static void bc_fill_and_sample_strip(struct wk_ctx *c, ID3D12GraphicsCommandList4 *cl,
				     ID3D12RootSignature *rs, ID3D12PipelineState *pso_fill,
				     ID3D12PipelineState *pso_samp, ID3D12DescriptorHeap *heap,
				     D3D12_GPU_VIRTUAL_ADDRESS cb_va,
				     D3D12_CPU_DESCRIPTOR_HANDLE r0, ID3D12Resource *tex,
				     UINT uav_tbl_base, UINT srv_idx, UINT pat, UINT w, UINT x0, UINT x1)
{
	UINT push[12] = { 0 };

	ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
	ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_fill);
	ID3D12GraphicsCommandList4_SetComputeRootConstantBufferView(cl, 1, cb_va);
	ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 2, wk_gpu(heap, c->inc_srv, uav_tbl_base));
	ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 3, wk_gpu(heap, c->inc_srv, 0));
	push[1] = pat; push[2] = w;
	ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 0, 12, push, 0);
	ID3D12GraphicsCommandList4_Dispatch(cl, w / 8u, w / 8u, 1);
	wk_barrier_tr(cl, tex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
	ID3D12GraphicsCommandList4_OMSetRenderTargets(cl, 1, &r0, FALSE, NULL);
	ID3D12GraphicsCommandList4_SetGraphicsRootSignature(cl, rs);
	ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_samp);
	ID3D12GraphicsCommandList4_SetGraphicsRootConstantBufferView(cl, 1, cb_va);
	ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 2, wk_gpu(heap, c->inc_srv, 0));
	ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 3, wk_gpu(heap, c->inc_srv, 0));
	push[0] = srv_idx; push[4] = x0; push[5] = x1;
	ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 12, push, 0);
	ID3D12GraphicsCommandList4_DrawInstanced(cl, 3, 1, 0, 0);
}

int wk_case_bindless_bc_cube(struct wk_ctx *c)
{
	static const DXGI_FORMAT fmts[6] = {
		DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC1_UNORM_SRGB,
		DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_BC4_UNORM,
		DXGI_FORMAT_BC5_UNORM, DXGI_FORMAT_BC7_UNORM,
	};
	static const char *const fmt_names[6] = {
		"BC1", "BC1_sRGB", "BC3", "BC4", "BC5", "BC7"
	};

	ID3D12RootSignature *rs = NULL;
	ID3D12PipelineState *pso_grid = NULL, *pso_probe = NULL, *pso_fill = NULL, *pso_samp = NULL, *pso_cube = NULL;
	ID3D12DescriptorHeap *heap = NULL, *rtv_h = NULL;
	ID3D12Resource *bc_tex[BC_TEX_COUNT] = { 0 };
	ID3D12Resource *raw_u64 = NULL, *bc1_copy = NULL, *raw_u128_c = NULL, *bc6_cube = NULL;
	ID3D12Resource *cube_arr = NULL, *cube_rt = NULL;
	ID3D12Heap *al_heap = NULL;
	ID3D12Resource *texA = NULL, *texB = NULL, *texC = NULL;
	ID3D12Resource *cb_info = NULL, *rb_uav = NULL, *rt_out = NULL;
	D3D12_CLEAR_VALUE cv_rt = { DXGI_FORMAT_R8G8B8A8_UNORM, { .Color = { 0.04f, 0.04f, 0.04f, 1.0f } } };
	D3D12_CLEAR_VALUE cv_c  = { DXGI_FORMAT_R11G11B10_FLOAT, { .Color = { 0.0f, 0.0f, 0.0f, 1.0f } } };
	D3D12_CLEAR_VALUE cv_f4 = { DXGI_FORMAT_R16G16B16A16_FLOAT, { .Color = { 0.0f, 0.0f, 0.0f, 1.0f } } };
	UINT *rgba = NULL;
	float probe_rb[112 * 4];
	char path[MAX_PATH];
	UINT k, i;
	int fails = 0, err = 1;

	if (wk_make_rs_from_blob(c, wk_vs_bc_fs, sizeof(wk_vs_bc_fs), &rs) ||
	    bc_make_gfx_pso(c, rs, wk_ps_bc_grid, sizeof(wk_ps_bc_grid), DXGI_FORMAT_R8G8B8A8_UNORM, &pso_grid) ||
	    bc_make_gfx_pso(c, rs, wk_ps_alias_tex_sample, sizeof(wk_ps_alias_tex_sample), DXGI_FORMAT_R8G8B8A8_UNORM, &pso_samp) ||
	    bc_make_gfx_pso(c, rs, wk_ps_cube_face_fill, sizeof(wk_ps_cube_face_fill), DXGI_FORMAT_R11G11B10_FLOAT, &pso_cube) ||
	    wk_make_cs_pso(c, rs, wk_cs_bc_probe, sizeof(wk_cs_bc_probe), &pso_probe) ||
	    wk_make_cs_pso(c, rs, wk_cs_alias_tex_fill, sizeof(wk_cs_alias_tex_fill), &pso_fill) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 128, TRUE, &heap) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 32, FALSE, &rtv_h) ||
	    wk_buf(c, &wk_def_heap, 4096, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &rb_uav) ||
	    wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
		     D3D12_RESOURCE_STATE_RENDER_TARGET, &cv_rt, &rt_out))
		goto out;

	/* 1. Create & upload 24 bindless BC textures (slots 32..55 in heap) */
	{
		struct bc_info_cb info;
		memset(&info, 0, sizeof(info));

		for (k = 0; k < BC_TEX_COUNT; k++) {
			DXGI_FORMAT fmt = fmts[k >> 2u];
			D3D12_SHADER_RESOURCE_VIEW_DESC sv;

			if (wk_tex2d(c, BC_TEX_SZ, BC_TEX_SZ, 1, BC_TEX_MIPS, 1, fmt,
				     D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &bc_tex[k]) ||
			    bc_upload_all_mips(c, bc_tex[k], fmt, k))
				goto out;

			memset(&sv, 0, sizeof(sv));
			sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			sv.Format = fmt;
			sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			sv.Texture2D.MipLevels = BC_TEX_MIPS;
			ID3D12Device_CreateShaderResourceView(c->dev, bc_tex[k], &sv, wk_cpu(heap, c->inc_srv, 32u + k));
			info.idx[k] = 32u + k;
		}
		if (wk_upload_buf(c, &info, sizeof(info), &cb_info))
			goto out;
	}

	/* 2. Raw R32G32_UINT (8x8) -> CopyTextureRegion -> BC1_UNORM (32x32) (WickedEngine BlockCompress path!) */
	{
		uint8_t blocks[8 * 8 * 8];
		uint8_t one[8];
		ID3D12CommandAllocator *al = NULL;
		ID3D12GraphicsCommandList4 *cl = NULL;
		D3D12_TEXTURE_COPY_LOCATION sloc, dloc;
		D3D12_SHADER_RESOURCE_VIEW_DESC sv;

		encode_bc1_solid(40, 220, 180, one); /* distinct teal */
		for (i = 0; i < 64u; i++)
			memcpy(blocks + i * 8u, one, 8u);
		if (wk_tex2d(c, 8, 8, 1, 1, 1, DXGI_FORMAT_R32G32_UINT, D3D12_RESOURCE_FLAG_NONE,
			     D3D12_RESOURCE_STATE_COPY_DEST, NULL, &raw_u64) ||
		    wk_upload_tex2d(c, raw_u64, D3D12_RESOURCE_STATE_COPY_DEST, 8, 8, 8, blocks) ||
		    wk_tex2d(c, 32, 32, 1, 1, 1, DXGI_FORMAT_BC1_UNORM, D3D12_RESOURCE_FLAG_NONE,
			     D3D12_RESOURCE_STATE_COPY_DEST, NULL, &bc1_copy))
			goto out;
		if (wk_alloc_list(c, &al, &cl))
			goto out;
		wk_barrier_tr(cl, raw_u64, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
		memset(&sloc, 0, sizeof(sloc));
		sloc.pResource = raw_u64; sloc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sloc.SubresourceIndex = 0;
		memset(&dloc, 0, sizeof(dloc));
		dloc.pResource = bc1_copy; dloc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dloc.SubresourceIndex = 0;
		ID3D12GraphicsCommandList4_CopyTextureRegion(cl, &dloc, 0, 0, 0, &sloc, NULL);
		wk_barrier_tr(cl, bc1_copy, D3D12_RESOURCE_STATE_COPY_DEST,
			      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		if (wk_run_list(c, cl, "bc1_raw_copy")) {
			WK_RELEASE(cl); WK_RELEASE(al);
			goto out;
		}
		WK_RELEASE(cl); WK_RELEASE(al);

		memset(&sv, 0, sizeof(sv));
		sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		sv.Format = DXGI_FORMAT_BC1_UNORM;
		sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		sv.Texture2D.MipLevels = 1;
		ID3D12Device_CreateShaderResourceView(c->dev, bc1_copy, &sv, wk_cpu(heap, c->inc_srv, 58));
	}

	/* 2b. Raw R32G32B32A32_UINT (4x4x6) -> CopyTextureRegion -> BC6H_UF16 TextureCube (16x16x6) -> slot 59 */
	{
		static const uint16_t bc6_rgb[6][3] = {
			{ 0x1F0u, 0x140u, 0x140u }, { 0x140u, 0x1F0u, 0x140u }, { 0x140u, 0x140u, 0x1F0u },
			{ 0x1F0u, 0x1E0u, 0x140u }, { 0x140u, 0x1F0u, 0x1E0u }, { 0x1E0u, 0x140u, 0x1F0u },
		};
		ID3D12Resource *ups6[6] = { 0 };
		ID3D12CommandAllocator *al = NULL;
		ID3D12GraphicsCommandList4 *cl = NULL;
		D3D12_SHADER_RESOURCE_VIEW_DESC sv;
		UINT f;

		if (wk_tex2d(c, 4, 4, 6, 1, 1, DXGI_FORMAT_R32G32B32A32_UINT, D3D12_RESOURCE_FLAG_NONE,
			     D3D12_RESOURCE_STATE_COPY_DEST, NULL, &raw_u128_c) ||
		    wk_tex2d(c, 16, 16, 6, 1, 1, DXGI_FORMAT_BC6H_UF16, D3D12_RESOURCE_FLAG_NONE,
			     D3D12_RESOURCE_STATE_COPY_DEST, NULL, &bc6_cube) ||
		    wk_alloc_list(c, &al, &cl))
			goto out;
		for (f = 0; f < 6u; f++) {
			uint8_t blk[16]; unsigned char *p = NULL; D3D12_RANGE rng = { 0, 0 };
			D3D12_TEXTURE_COPY_LOCATION sloc, dloc;
			encode_bc6h_solid(bc6_rgb[f][0], bc6_rgb[f][1], bc6_rgb[f][2], blk);
			if (wk_buf(c, &wk_up_heap, 256u * 4u, D3D12_RESOURCE_FLAG_NONE,
				   D3D12_RESOURCE_STATE_GENERIC_READ, &ups6[f]) ||
			    FAILED(ID3D12Resource_Map(ups6[f], 0, &rng, (void **)&p))) {
				WK_RELEASE(cl); WK_RELEASE(al);
				for (i = 0; i < 6u; i++) WK_RELEASE(ups6[i]);
				goto out;
			}
			for (UINT y = 0; y < 4u; y++)
				for (UINT x = 0; x < 4u; x++)
					memcpy(p + y * 256u + x * 16u, blk, 16u);
			ID3D12Resource_Unmap(ups6[f], 0, NULL);
			memset(&sloc, 0, sizeof(sloc));
			sloc.pResource = ups6[f]; sloc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
			sloc.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R32G32B32A32_UINT;
			sloc.PlacedFootprint.Footprint.Width = 4; sloc.PlacedFootprint.Footprint.Height = 4;
			sloc.PlacedFootprint.Footprint.Depth = 1; sloc.PlacedFootprint.Footprint.RowPitch = 256;
			memset(&dloc, 0, sizeof(dloc));
			dloc.pResource = raw_u128_c; dloc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dloc.SubresourceIndex = f;
			ID3D12GraphicsCommandList4_CopyTextureRegion(cl, &dloc, 0, 0, 0, &sloc, NULL);
		}
		wk_barrier_tr(cl, raw_u128_c, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
		for (f = 0; f < 6u; f++) {
			D3D12_TEXTURE_COPY_LOCATION sloc, dloc;
			memset(&sloc, 0, sizeof(sloc)); memset(&dloc, 0, sizeof(dloc));
			sloc.pResource = raw_u128_c; sloc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sloc.SubresourceIndex = f;
			dloc.pResource = bc6_cube;   dloc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dloc.SubresourceIndex = f;
			ID3D12GraphicsCommandList4_CopyTextureRegion(cl, &dloc, 0, 0, 0, &sloc, NULL);
		}
		wk_barrier_tr(cl, bc6_cube, D3D12_RESOURCE_STATE_COPY_DEST,
			      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		if (wk_run_list(c, cl, "bc6_cube_copy")) {
			WK_RELEASE(cl); WK_RELEASE(al);
			for (i = 0; i < 6u; i++) WK_RELEASE(ups6[i]);
			goto out;
		}
		WK_RELEASE(cl); WK_RELEASE(al);
		for (i = 0; i < 6u; i++) WK_RELEASE(ups6[i]);
		memset(&sv, 0, sizeof(sv));
		sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		sv.Format = DXGI_FORMAT_BC6H_UF16; sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
		sv.TextureCube.MipLevels = 1;
		ID3D12Device_CreateShaderResourceView(c->dev, bc6_cube, &sv, wk_cpu(heap, c->inc_srv, 59));
	}

	/* 3. TextureCubeArray (2 cubes = 12 slices, 16x16, 4 mips, R16G16B16A16_FLOAT) -> slot 56 */
	{
		ID3D12Resource *ups[48] = { 0 };
		ID3D12CommandAllocator *al = NULL;
		ID3D12GraphicsCommandList4 *cl = NULL;
		D3D12_SHADER_RESOURCE_VIEW_DESC sv;
		UINT slice, m;

		if (wk_tex2d(c, 16, 16, 12, 4, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_NONE,
			     D3D12_RESOURCE_STATE_COPY_DEST, NULL, &cube_arr))
			goto out;
		if (wk_alloc_list(c, &al, &cl))
			goto out;

		for (slice = 0; slice < 12u; slice++) {
			for (m = 0; m < 4u; m++) {
				UINT sub = m + slice * 4u;
				UINT mw = 16u >> m;
				UINT pitch = (UINT)WK_ALIGN((UINT64)mw * 8u, 256u);
				UINT64 total = (UINT64)pitch * mw;
				float rgb[3];
				uint16_t h4[4];
				unsigned char *p = NULL;
				D3D12_RANGE rng = { 0, 0 };
				D3D12_TEXTURE_COPY_LOCATION sloc, dloc;
				UINT x, y;

				cubearr_color(slice / 6u, slice % 6u, m, rgb);
				h4[0] = wk_f32_to_f16(rgb[0]);
				h4[1] = wk_f32_to_f16(rgb[1]);
				h4[2] = wk_f32_to_f16(rgb[2]);
				h4[3] = wk_f32_to_f16(1.0f);

				if (wk_buf(c, &wk_up_heap, total, D3D12_RESOURCE_FLAG_NONE,
					   D3D12_RESOURCE_STATE_GENERIC_READ, &ups[sub]) ||
				    FAILED(ID3D12Resource_Map(ups[sub], 0, &rng, (void **)&p))) {
					WK_RELEASE(cl); WK_RELEASE(al);
					for (i = 0; i < 48u; i++) WK_RELEASE(ups[i]);
					goto out;
				}
				for (y = 0; y < mw; y++)
					for (x = 0; x < mw; x++)
						memcpy(p + (size_t)y * pitch + (size_t)x * 8u, h4, 8u);
				ID3D12Resource_Unmap(ups[sub], 0, NULL);

				memset(&sloc, 0, sizeof(sloc));
				sloc.pResource = ups[sub];
				sloc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
				sloc.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
				sloc.PlacedFootprint.Footprint.Width = mw;
				sloc.PlacedFootprint.Footprint.Height = mw;
				sloc.PlacedFootprint.Footprint.Depth = 1;
				sloc.PlacedFootprint.Footprint.RowPitch = pitch;
				memset(&dloc, 0, sizeof(dloc));
				dloc.pResource = cube_arr;
				dloc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
				dloc.SubresourceIndex = sub;
				ID3D12GraphicsCommandList4_CopyTextureRegion(cl, &dloc, 0, 0, 0, &sloc, NULL);
			}
		}
		wk_barrier_tr(cl, cube_arr, D3D12_RESOURCE_STATE_COPY_DEST,
			      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		if (wk_run_list(c, cl, "cube_arr_up")) {
			WK_RELEASE(cl); WK_RELEASE(al);
			for (i = 0; i < 48u; i++) WK_RELEASE(ups[i]);
			goto out;
		}
		WK_RELEASE(cl); WK_RELEASE(al);
		for (i = 0; i < 48u; i++) WK_RELEASE(ups[i]);

		memset(&sv, 0, sizeof(sv));
		sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		sv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
		sv.TextureCubeArray.MostDetailedMip = 0;
		sv.TextureCubeArray.MipLevels = 4;
		sv.TextureCubeArray.First2DArrayFace = 0;
		sv.TextureCubeArray.NumCubes = 2;
		ID3D12Device_CreateShaderResourceView(c->dev, cube_arr, &sv, wk_cpu(heap, c->inc_srv, 56));
	}

	/* 4. TextureCube<half4> (16x16x6, 4 mips, R11G11B10_FLOAT) rendered via 2D-array RTVs -> slot 57 */
	{
		ID3D12CommandAllocator *al = NULL;
		ID3D12GraphicsCommandList4 *cl = NULL;
		D3D12_SHADER_RESOURCE_VIEW_DESC sv;
		UINT f, m;

		if (wk_tex2d(c, 16, 16, 6, 4, 1, DXGI_FORMAT_R11G11B10_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
			     D3D12_RESOURCE_STATE_RENDER_TARGET, &cv_c, &cube_rt))
			goto out;
		if (wk_alloc_list(c, &al, &cl))
			goto out;
		ID3D12GraphicsCommandList4_SetGraphicsRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_cube);
		ID3D12GraphicsCommandList4_IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

		for (f = 0; f < 6u; f++) {
			for (m = 0; m < 3u; m++) {
				UINT rslot = 4u + f * 3u + m; /* RTV slots 4..21 */
				UINT mw = 16u >> m;
				D3D12_RENDER_TARGET_VIEW_DESC rv;
				D3D12_VIEWPORT vp = { 0, 0, (float)mw, (float)mw, 0, 1 };
				D3D12_RECT sc = { 0, 0, (LONG)mw, (LONG)mw };
				D3D12_CPU_DESCRIPTOR_HANDLE rh = wk_cpu(rtv_h, c->inc_rtv, rslot);
				UINT push[12] = { 0, 0, f, m, 0, 0, 0, 0, 0, 0, 0, 0 };

				memset(&rv, 0, sizeof(rv));
				rv.Format = DXGI_FORMAT_R11G11B10_FLOAT;
				rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
				rv.Texture2DArray.MipSlice = m;
				rv.Texture2DArray.FirstArraySlice = f;
				rv.Texture2DArray.ArraySize = 1;
				ID3D12Device_CreateRenderTargetView(c->dev, cube_rt, &rv, rh);

				ID3D12GraphicsCommandList4_OMSetRenderTargets(cl, 1, &rh, FALSE, NULL);
				ID3D12GraphicsCommandList4_RSSetViewports(cl, 1, &vp);
				ID3D12GraphicsCommandList4_RSSetScissorRects(cl, 1, &sc);
				ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 12, push, 0);
				ID3D12GraphicsCommandList4_DrawInstanced(cl, 3, 1, 0, 0);
			}
		}
		wk_barrier_tr(cl, cube_rt, D3D12_RESOURCE_STATE_RENDER_TARGET,
			      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		if (wk_run_list(c, cl, "cube_rt_fill")) {
			WK_RELEASE(cl); WK_RELEASE(al);
			goto out;
		}
		WK_RELEASE(cl); WK_RELEASE(al);

		memset(&sv, 0, sizeof(sv));
		sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		sv.Format = DXGI_FORMAT_R11G11B10_FLOAT;
		sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
		sv.TextureCube.MipLevels = 4;
		ID3D12Device_CreateShaderResourceView(c->dev, cube_rt, &sv, wk_cpu(heap, c->inc_srv, 57));
	}

	/* 5. Placed texture aliasing on a single 4 MiB DEFAULT RT/DS texture heap */
	{
		D3D12_HEAP_DESC hd;
		D3D12_RESOURCE_DESC rd;

		memset(&hd, 0, sizeof(hd));
		hd.SizeInBytes = 4ull * 1024ull * 1024ull;
		hd.Properties = wk_def_heap;
		hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
		hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES;
		WK_CHECK("CreateHeap(tex_alias)",
			 ID3D12Device_CreateHeap(c->dev, &hd, &IID_ID3D12Heap, (void **)&al_heap));

		memset(&rd, 0, sizeof(rd));
		rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		rd.Width = 64; rd.Height = 64; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
		rd.SampleDesc.Count = 1;
		rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

		rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		WK_CHECK("CreatePlacedResource(texA)",
			 ID3D12Device_CreatePlacedResource(c->dev, al_heap, 0, &rd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
							   &cv_rt, &IID_ID3D12Resource, (void **)&texA));
		rd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		WK_CHECK("CreatePlacedResource(texB)",
			 ID3D12Device_CreatePlacedResource(c->dev, al_heap, 0, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET,
							   &cv_f4, &IID_ID3D12Resource, (void **)&texB));
	}

	/* Setup RTV0 = rt_out, RTV1 = texA, RTV2 = texB, UAV1 = rb_uav (slot 9), SRV slots 60/61 for texA/texB */
	{
		D3D12_UNORDERED_ACCESS_VIEW_DESC uv;
		D3D12_SHADER_RESOURCE_VIEW_DESC sv;

		ID3D12Device_CreateRenderTargetView(c->dev, rt_out, NULL, wk_cpu(rtv_h, c->inc_rtv, 0));
		ID3D12Device_CreateRenderTargetView(c->dev, texA, NULL, wk_cpu(rtv_h, c->inc_rtv, 1));
		ID3D12Device_CreateRenderTargetView(c->dev, texB, NULL, wk_cpu(rtv_h, c->inc_rtv, 2));

		/* Table 0 = slots 0..11: t0..t7 (0..7), u0..u3 (8..11) */
		memset(&uv, 0, sizeof(uv));
		uv.Format = DXGI_FORMAT_R32_TYPELESS;
		uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uv.Buffer.NumElements = 1024;
		uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
		ID3D12Device_CreateUnorderedAccessView(c->dev, rb_uav, NULL, &uv, wk_cpu(heap, c->inc_srv, 9));

		/* Separate UAV views at slots 16, 24, 28 (each used as table 0 base - 8) for texA, texB, texC */
		memset(&uv, 0, sizeof(uv));
		uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		uv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		ID3D12Device_CreateUnorderedAccessView(c->dev, texA, NULL, &uv, wk_cpu(heap, c->inc_srv, 20));
		uv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		ID3D12Device_CreateUnorderedAccessView(c->dev, texB, NULL, &uv, wk_cpu(heap, c->inc_srv, 24));

		memset(&sv, 0, sizeof(sv));
		sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		sv.Texture2D.MipLevels = 1;
		sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		ID3D12Device_CreateShaderResourceView(c->dev, texA, &sv, wk_cpu(heap, c->inc_srv, 60));
		sv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		ID3D12Device_CreateShaderResourceView(c->dev, texB, &sv, wk_cpu(heap, c->inc_srv, 61));
	}

	/* 6. Run top-half BC + CubeArray + Cube render & compute probe + aliasing phases 0..2 */
	{
		ID3D12CommandAllocator *al = NULL;
		ID3D12GraphicsCommandList4 *cl = NULL;
		ID3D12DescriptorHeap *heaps[1] = { heap };
		D3D12_VIEWPORT vp = { 0, 0, 64, 64, 0, 1 };
		D3D12_RECT sc = { 0, 0, 64, 64 };
		D3D12_CPU_DESCRIPTOR_HANDLE r0 = wk_cpu(rtv_h, c->inc_rtv, 0);
		UINT push[12] = { 0 };

		if (wk_alloc_list(c, &al, &cl))
			goto out;

		ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 1, heaps);
		ID3D12GraphicsCommandList4_ClearRenderTargetView(cl, r0, cv_rt.Color, 0, NULL);

		/* Top half: BC grid + CubeArray + Cube + raw-copy BC1 */
		ID3D12GraphicsCommandList4_OMSetRenderTargets(cl, 1, &r0, FALSE, NULL);
		ID3D12GraphicsCommandList4_SetGraphicsRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_grid);
		ID3D12GraphicsCommandList4_SetGraphicsRootConstantBufferView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(cb_info));
		ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 2, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 3, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_RSSetViewports(cl, 1, &vp);
		ID3D12GraphicsCommandList4_RSSetScissorRects(cl, 1, &sc);
		ID3D12GraphicsCommandList4_IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		push[1] = 56u; push[2] = 57u; push[3] = 58u; push[6] = 59u;
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 12, push, 0);
		ID3D12GraphicsCommandList4_DrawInstanced(cl, 3, 1, 0, 0);

		/* Compute numerical probe of all 24 BC + CubeArray + Cube + raw-copy BC1 */
		ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_probe);
		ID3D12GraphicsCommandList4_SetComputeRootConstantBufferView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(cb_info));
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 2, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 3, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 0, 12, push, 0);
		ID3D12GraphicsCommandList4_Dispatch(cl, 1, 1, 1);

		D3D12_GPU_VIRTUAL_ADDRESS cb_va = ID3D12Resource_GetGPUVirtualAddress(cb_info);

		/* Alias phase 0..2: texA(red) -> alias texB(green) -> alias texA(blue) */
		bc_fill_and_sample_strip(c, cl, rs, pso_fill, pso_samp, heap, cb_va, r0, texA, 12u, 60u, 0u, 64u, 0u, 12u);

		wk_barrier_alias(cl, texA, texB);
		ID3D12GraphicsCommandList4_ClearRenderTargetView(cl, wk_cpu(rtv_h, c->inc_rtv, 2), cv_f4.Color, 0, NULL);
		wk_barrier_tr(cl, texB, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		bc_fill_and_sample_strip(c, cl, rs, pso_fill, pso_samp, heap, cb_va, r0, texB, 16u, 61u, 1u, 64u, 12u, 25u);

		wk_barrier_alias(cl, texB, texA);
		wk_barrier_tr(cl, texA, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		bc_fill_and_sample_strip(c, cl, rs, pso_fill, pso_samp, heap, cb_va, r0, texA, 12u, 60u, 2u, 64u, 25u, 38u);

		if (wk_run_list(c, cl, "bc_cube_p012")) {
			WK_RELEASE(cl); WK_RELEASE(al);
			goto out;
		}
		WK_RELEASE(cl); WK_RELEASE(al);
	}

	/* 7. Release texA, continue with texB (phase 3), then place NEW texC (32x32 R11G11B10F) over offset 0 (phase 4)! */
	WK_RELEASE(texA);
	{
		D3D12_RESOURCE_DESC rd;
		D3D12_UNORDERED_ACCESS_VIEW_DESC uv;
		D3D12_SHADER_RESOURCE_VIEW_DESC sv;
		ID3D12CommandAllocator *al = NULL;
		ID3D12GraphicsCommandList4 *cl = NULL;
		ID3D12DescriptorHeap *heaps[1] = { heap };
		D3D12_VIEWPORT vp = { 0, 0, 64, 64, 0, 1 };
		D3D12_RECT sc = { 0, 0, 64, 64 };
		D3D12_CPU_DESCRIPTOR_HANDLE r0 = wk_cpu(rtv_h, c->inc_rtv, 0);

		memset(&rd, 0, sizeof(rd));
		rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		rd.Width = 32; rd.Height = 32; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
		rd.Format = DXGI_FORMAT_R11G11B10_FLOAT; rd.SampleDesc.Count = 1;
		rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		WK_CHECK("CreatePlacedResource(texC)",
			 ID3D12Device_CreatePlacedResource(c->dev, al_heap, 0, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET,
							   &cv_c, &IID_ID3D12Resource, (void **)&texC));

		ID3D12Device_CreateRenderTargetView(c->dev, texC, NULL, wk_cpu(rtv_h, c->inc_rtv, 3));
		memset(&uv, 0, sizeof(uv));
		uv.Format = DXGI_FORMAT_R11G11B10_FLOAT; uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		ID3D12Device_CreateUnorderedAccessView(c->dev, texC, NULL, &uv, wk_cpu(heap, c->inc_srv, 28));
		memset(&sv, 0, sizeof(sv));
		sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		sv.Format = DXGI_FORMAT_R11G11B10_FLOAT; sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		sv.Texture2D.MipLevels = 1;
		ID3D12Device_CreateShaderResourceView(c->dev, texC, &sv, wk_cpu(heap, c->inc_srv, 62));

		if (wk_alloc_list(c, &al, &cl))
			goto out;
		ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 1, heaps);
		ID3D12GraphicsCommandList4_RSSetViewports(cl, 1, &vp);
		ID3D12GraphicsCommandList4_RSSetScissorRects(cl, 1, &sc);
		ID3D12GraphicsCommandList4_IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

		D3D12_GPU_VIRTUAL_ADDRESS cb_va = ID3D12Resource_GetGPUVirtualAddress(cb_info);

		wk_barrier_alias(cl, NULL, texB);
		wk_barrier_tr(cl, texB, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		bc_fill_and_sample_strip(c, cl, rs, pso_fill, pso_samp, heap, cb_va, r0, texB, 16u, 61u, 3u, 64u, 38u, 51u);

		wk_barrier_alias(cl, texB, texC);
		ID3D12GraphicsCommandList4_ClearRenderTargetView(cl, wk_cpu(rtv_h, c->inc_rtv, 3), cv_c.Color, 0, NULL);
		wk_barrier_tr(cl, texC, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		bc_fill_and_sample_strip(c, cl, rs, pso_fill, pso_samp, heap, cb_va, r0, texC, 20u, 62u, 4u, 32u, 51u, 64u);

		if (wk_run_list(c, cl, "bc_cube_p34")) {
			WK_RELEASE(cl); WK_RELEASE(al);
			goto out;
		}
		WK_RELEASE(cl); WK_RELEASE(al);
	}

	/* 8. Verify numerical probe readback and rendered image */
	if (wk_readback_buf(c, rb_uav, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, sizeof(probe_rb), probe_rb))
		goto out;
	rgba = (UINT *)malloc(64u * 64u * 4u);
	if (!rgba || wk_readback_tex2d_rgba8(c, rt_out, D3D12_RESOURCE_STATE_RENDER_TARGET, 64, 64, rgba))
		goto out;
	wk_out_path(c, "bindless_bc_cube_alias", "ppm", path, sizeof(path));
	wk_write_ppm(path, 64, 64, rgba);

	/* Check 24 BC textures (SampleLevel & SampleGrad) */
	for (UINT g = 0; g < 6u; g++) {
		int gbad_lvl = 0, gbad_grd = 0;
		for (UINT j = 0; j < 4u; j++) {
			float exp[3];
			UINT kk = g * 4u + j;
			const float *gl = &probe_rb[kk * 4u];
			const float *gg = &probe_rb[(24u + kk) * 4u];

			bc_expected_out(kk, j, exp);
			if (fabsf(gl[0] - exp[0]) > 0.03f || fabsf(gl[1] - exp[1]) > 0.03f || fabsf(gl[2] - exp[2]) > 0.03f) {
				printf("  [DIFF] BC %s[%u] mip=%u SampleLevel: got=(%.3f,%.3f,%.3f) exp=(%.3f,%.3f,%.3f)\n",
				       fmt_names[g], j, j, gl[0], gl[1], gl[2], exp[0], exp[1], exp[2]);
				gbad_lvl++;
			}
			if (fabsf(gg[0] - exp[0]) > 0.03f || fabsf(gg[1] - exp[1]) > 0.03f || fabsf(gg[2] - exp[2]) > 0.03f) {
				printf("  [DIFF] BC %s[%u] mip=%u SampleGrad:  got=(%.3f,%.3f,%.3f) exp=(%.3f,%.3f,%.3f)\n",
				       fmt_names[g], j, j, gg[0], gg[1], gg[2], exp[0], exp[1], exp[2]);
				gbad_grd++;
			}
		}
		if (!gbad_lvl && !gbad_grd)
			printf("  [OK] BC %s (4 textures, mips 0..3): SampleLevel & SampleGrad exact\n", fmt_names[g]);
		fails += gbad_lvl + gbad_grd;
	}

	/* Check CubeArray (36 entries: 2 cubes x 6 faces x 3 mips) */
	{
		int cbad = 0;
		UINT idx = 48u;
		for (UINT cube = 0; cube < 2u; cube++) {
			for (UINT face = 0; face < 6u; face++) {
				for (UINT m = 0; m < 3u; m++) {
					float exp[3];
					const float *got = &probe_rb[idx * 4u];
					cubearr_color(cube, face, m, exp);
					if (fabsf(got[0] - exp[0]) > 0.03f || fabsf(got[1] - exp[1]) > 0.03f || fabsf(got[2] - exp[2]) > 0.03f) {
						if (cbad < 6)
							printf("  [DIFF] CubeArray c=%u f=%u m=%u: got=(%.3f,%.3f,%.3f) exp=(%.3f,%.3f,%.3f)\n",
							       cube, face, m, got[0], got[1], got[2], exp[0], exp[1], exp[2]);
						cbad++;
					}
					idx++;
				}
			}
		}
		printf("  [%s] TextureCubeArray (2x6x3=36): %d/36 diffs\n", cbad ? "DIFF" : "OK", cbad);
		fails += cbad;
	}

	/* Check TextureCube<half4> (18 entries: 6 faces x 3 mips) */
	{
		static const float fcol[6][3] = {
			{ 0.92f, 0.16f, 0.16f }, { 0.16f, 0.88f, 0.16f }, { 0.16f, 0.32f, 0.94f },
			{ 0.92f, 0.86f, 0.16f }, { 0.16f, 0.88f, 0.88f }, { 0.90f, 0.20f, 0.86f },
		};
		int cbad = 0;
		UINT idx = 84u;
		for (UINT f = 0; f < 6u; f++) {
			for (UINT m = 0; m < 3u; m++) {
				float ms = 1.0f - 0.22f * (float)m;
				const float *got = &probe_rb[idx * 4u];
				if (fabsf(got[0] - fcol[f][0] * ms) > 0.04f ||
				    fabsf(got[1] - fcol[f][1] * ms) > 0.04f ||
				    fabsf(got[2] - fcol[f][2] * ms) > 0.04f) {
					if (cbad < 6)
						printf("  [DIFF] TextureCube f=%u m=%u: got=(%.3f,%.3f,%.3f) exp=(%.3f,%.3f,%.3f)\n",
						       f, m, got[0], got[1], got[2], fcol[f][0] * ms, fcol[f][1] * ms, fcol[f][2] * ms);
					cbad++;
				}
				idx++;
			}
		}
		printf("  [%s] TextureCube<half4> RTV->SRV (6x3=18): %d/18 diffs\n", cbad ? "DIFF" : "OK", cbad);
		fails += cbad;
	}

	/* Check raw R32G32_UINT -> BC1_UNORM CopyTextureRegion */
	{
		const float *got = &probe_rb[102u * 4u];
		uint16_t c565 = pack_rgb565(40, 220, 180);
		float er = (float)((c565 >> 11) & 31u) / 31.0f;
		float eg = (float)((c565 >> 5) & 63u) / 63.0f;
		float eb = (float)(c565 & 31u) / 31.0f;
		bool ok = (fabsf(got[0] - er) < 0.03f && fabsf(got[1] - eg) < 0.03f && fabsf(got[2] - eb) < 0.03f);
		printf("  [%s] raw_R32G32U_to_BC1_copy: got=(%.3f,%.3f,%.3f) exp=(%.3f,%.3f,%.3f)\n",
		       ok ? "OK" : "DIFF", got[0], got[1], got[2], er, eg, eb);
		if (!ok) fails++;
	}

	/* Check raw R32G32B32A32_UINT (6 slices) -> BC6H_UF16 TextureCube CopyTextureRegion */
	{
		static const uint16_t bc6_rgb[6][3] = {
			{ 0x1F0u, 0x140u, 0x140u }, { 0x140u, 0x1F0u, 0x140u }, { 0x140u, 0x140u, 0x1F0u },
			{ 0x1F0u, 0x1E0u, 0x140u }, { 0x140u, 0x1F0u, 0x1E0u }, { 0x1E0u, 0x140u, 0x1F0u },
		};
		int b6bad = 0;
		for (UINT f = 0; f < 6u; f++) {
			const float *got = &probe_rb[(103u + f) * 4u];
			float er = bc6h_u10_to_f32(bc6_rgb[f][0]);
			float eg = bc6h_u10_to_f32(bc6_rgb[f][1]);
			float eb = bc6h_u10_to_f32(bc6_rgb[f][2]);
			if (fabsf(got[0] - er) > 0.04f || fabsf(got[1] - eg) > 0.04f || fabsf(got[2] - eb) > 0.04f) {
				printf("  [DIFF] raw_to_BC6H_cube f=%u: got=(%.3f,%.3f,%.3f) exp=(%.3f,%.3f,%.3f)\n",
				       f, got[0], got[1], got[2], er, eg, eb);
				b6bad++;
			}
		}
		printf("  [%s] raw_R32G32B32A32U_to_BC6H_cube (6 faces): %d/6 diffs\n", b6bad ? "DIFF" : "OK", b6bad);
		fails += b6bad;
	}
	/* Check GetDimensions on bindless TextureCube and TextureCubeArray */
	{
		UINT dims[4];
		bool okd;
		memcpy(dims, &probe_rb[109u * 4u], 16);
		okd = (dims[0] == 16u && dims[1] == 4u && dims[2] == 2u && dims[3] == 4u);
		printf("  [%s] cube_GetDimensions: cube=(w=%u,mips=%u) cubearr=(cubes=%u,mips=%u) exp=(16,4,2,4)\n",
		       okd ? "OK" : "DIFF", dims[0], dims[1], dims[2], dims[3]);
		if (!okd) fails++;
	}

	/* Check 5 placed-texture aliasing strips in bottom half (y=48, x=6,18,31,44,57) */
	{
		static const UINT xs[5] = { 6u, 18u, 31u, 44u, 57u };
		static const char *const snames[5] = {
			"texA_init(red)", "texB_alias(green)", "texA_realias(blue)",
			"texB_after_relA(yellow)", "texC_new_over0(magenta)"
		};
		static const int exp_rgb[5][3] = {
			{ 230,  76,  51 },
			{  51, 217,  76 },
			{  62,  83, 235 },
			{ 235, 178,  56 },
			{ 209,  64, 205 },
		};
		for (i = 0; i < 5u; i++) {
			UINT p = rgba[48u * 64u + xs[i]];
			int gr = (int)(p & 255u), gg = (int)((p >> 8) & 255u), gb = (int)((p >> 16) & 255u);
			bool ok = (abs(gr - exp_rgb[i][0]) <= 22 && abs(gg - exp_rgb[i][1]) <= 22 && abs(gb - exp_rgb[i][2]) <= 22);
			printf("  [%s] placed_tex_%s: got=(%d,%d,%d) exp~=(%d,%d,%d)\n",
			       ok ? "OK" : "DIFF", snames[i], gr, gg, gb, exp_rgb[i][0], exp_rgb[i][1], exp_rgb[i][2]);
			if (!ok) fails++;
		}
	}

	printf("  bindless_bc_cube_alias total sub-failures: %d\n", fails);
	err = fails ? 1 : 0;
out:
	free(rgba);
	WK_RELEASE(texC); WK_RELEASE(texB); WK_RELEASE(texA); WK_RELEASE(al_heap);
	WK_RELEASE(cube_rt); WK_RELEASE(cube_arr);
	WK_RELEASE(bc6_cube); WK_RELEASE(raw_u128_c);
	WK_RELEASE(bc1_copy); WK_RELEASE(raw_u64);
	for (k = 0; k < BC_TEX_COUNT; k++) WK_RELEASE(bc_tex[k]);
	WK_RELEASE(rt_out); WK_RELEASE(rb_uav); WK_RELEASE(cb_info);
	WK_RELEASE(rtv_h); WK_RELEASE(heap);
	WK_RELEASE(pso_cube); WK_RELEASE(pso_samp); WK_RELEASE(pso_fill); WK_RELEASE(pso_probe); WK_RELEASE(pso_grid);
	WK_RELEASE(rs);
	return err;
}
