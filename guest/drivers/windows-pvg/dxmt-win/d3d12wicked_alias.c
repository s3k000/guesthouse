// SPDX-License-Identifier: MIT
// Isolated repro cases: depth_copy_typeless, depth_msaa_resolve, ib_placed_alias.

#include "d3d12wicked.h"
#include "wicked/wicked_shaders.h"

struct rp_frame_cb {
	UINT f_inst_buf;
	UINT f_geom_buf;
	UINT f_sky_tex;
	UINT f_shadow_tex;
	UINT pad[60];
};

struct rp_cam_cb {
	float vp[16];
	float clip_plane[4];
	UINT pad[44];
};

struct rp_extra_cb {
	float tint[4];
	UINT pad[60];
};

struct rp_geom {
	int vb_pos_wind;
	int ib_reorder;
	UINT flags;
	UINT prim_id;
};

struct rp_inst {
	float row0[4];
	float row1[4];
	float row2[4];
	float color[4];
};

static int make_gfx_pso(struct wk_ctx *c, ID3D12RootSignature *rs,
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
	WK_CHECK("CreateGraphicsPipelineState",
		 ID3D12Device_CreateGraphicsPipelineState(c->dev, &gd, &IID_ID3D12PipelineState, (void **)out));
	return 0;
}

/* Minimal standalone repro: CopyResource(R32_TYPELESS NONE, R32_TYPELESS ALLOW_DEPTH_STENCIL) */
int wk_case_depth_copy_typeless(struct wk_ctx *c)
{
	ID3D12RootSignature *rs = NULL;
	ID3D12PipelineState *pso = NULL;
	ID3D12DescriptorHeap *rtv_h = NULL, *dsv_h = NULL;
	ID3D12Resource *dsrc = NULL, *ddst = NULL, *rt = NULL;
	ID3D12CommandAllocator *al = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	D3D12_CLEAR_VALUE cv_d = { DXGI_FORMAT_D32_FLOAT, { .DepthStencil = { 0.0f, 0 } } };
	D3D12_CLEAR_VALUE cv_c = { DXGI_FORMAT_R8G8B8A8_UNORM, { .Color = { 0, 0, 0, 1 } } };
	UINT *raw = NULL;
	float z = 0.0f;
	int err = 1;

	if (wk_make_rs_from_blob(c, wk_vs_quad_z, sizeof(wk_vs_quad_z), &rs) ||
	    make_gfx_pso(c, rs, wk_vs_quad_z, sizeof(wk_vs_quad_z),
			 wk_ps_color_only, sizeof(wk_ps_color_only),
			 DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_D32_FLOAT, &pso) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, FALSE, &rtv_h) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, FALSE, &dsv_h) ||
	    wk_tex2d(c, 32, 32, 1, 1, 1, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv_d, &dsrc) ||
	    wk_tex2d(c, 32, 32, 1, 1, 1, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &ddst) ||
	    wk_tex2d(c, 32, 32, 1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv_c, &rt))
		goto out;

	{
		D3D12_DEPTH_STENCIL_VIEW_DESC dsv;
		ID3D12Device_CreateRenderTargetView(c->dev, rt, NULL, wk_cpu(rtv_h, c->inc_rtv, 0));
		memset(&dsv, 0, sizeof(dsv));
		dsv.Format = DXGI_FORMAT_D32_FLOAT;
		dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
		ID3D12Device_CreateDepthStencilView(c->dev, dsrc, &dsv, wk_cpu(dsv_h, c->inc_dsv, 0));
	}

	if (wk_alloc_list(c, &al, &cl)) goto out;
	{
		D3D12_VIEWPORT vp = { 0, 0, 32, 32, 0, 1 };
		D3D12_RECT sc = { 0, 0, 32, 32 };
		D3D12_CPU_DESCRIPTOR_HANDLE r0 = wk_cpu(rtv_h, c->inc_rtv, 0);
		D3D12_CPU_DESCRIPTOR_HANDLE d0 = wk_cpu(dsv_h, c->inc_dsv, 0);
		float push[8] = { -1.0f, -1.0f, 1.0f, 1.0f, 0.75f, 0, 0, 0 };

		ID3D12GraphicsCommandList4_ClearRenderTargetView(cl, r0, cv_c.Color, 0, NULL);
		ID3D12GraphicsCommandList4_ClearDepthStencilView(cl, d0, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, NULL);
		ID3D12GraphicsCommandList4_OMSetRenderTargets(cl, 1, &r0, FALSE, &d0);
		ID3D12GraphicsCommandList4_SetGraphicsRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso);
		ID3D12GraphicsCommandList4_RSSetViewports(cl, 1, &vp);
		ID3D12GraphicsCommandList4_RSSetScissorRects(cl, 1, &sc);
		ID3D12GraphicsCommandList4_IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 8, push, 0);
		ID3D12GraphicsCommandList4_DrawInstanced(cl, 6, 1, 0, 0);
		wk_barrier_tr(cl, dsrc, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE);
		ID3D12GraphicsCommandList4_CopyResource(cl, ddst, dsrc);
	}
	if (wk_run_list(c, cl, "depth_copy_typeless")) goto out;

	raw = (UINT *)malloc(32u * 32u * 4u);
	if (!raw || wk_readback_tex2d_rgba8(c, ddst, D3D12_RESOURCE_STATE_COPY_DEST, 32, 32, raw)) goto out;
	memcpy(&z, &raw[16 * 32 + 16], 4);
	printf("  depth_copy_typeless: got_z=%.4f raw=0x%08x (exp 0.7500)\n", z, raw[16 * 32 + 16]);
	if (fabsf(z - 0.75f) > 0.01f)
		goto out;
	err = 0;
out:
	free(raw);
	WK_RELEASE(cl); WK_RELEASE(al);
	WK_RELEASE(rt); WK_RELEASE(ddst); WK_RELEASE(dsrc);
	WK_RELEASE(dsv_h); WK_RELEASE(rtv_h); WK_RELEASE(pso); WK_RELEASE(rs);
	return err;
}

/* Minimal standalone repro: ResolveSubresourceRegion(1x R32_TYPELESS NONE, 4x D32_FLOAT) */
int wk_case_depth_msaa_resolve(struct wk_ctx *c)
{
	ID3D12RootSignature *rs = NULL;
	ID3D12PipelineState *pso = NULL;
	ID3D12DescriptorHeap *rtv_h = NULL, *dsv_h = NULL;
	ID3D12Resource *ms_d = NULL, *res_d = NULL, *ms_c = NULL;
	ID3D12CommandAllocator *al = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	D3D12_CLEAR_VALUE cv_d = { DXGI_FORMAT_D32_FLOAT, { .DepthStencil = { 0.0f, 0 } } };
	D3D12_CLEAR_VALUE cv_c = { DXGI_FORMAT_R8G8B8A8_UNORM, { .Color = { 0, 0, 0, 1 } } };
	UINT *raw = NULL;
	float z = 0.0f;
	int err = 1;

	if (wk_make_rs_from_blob(c, wk_vs_quad_z, sizeof(wk_vs_quad_z), &rs) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, FALSE, &rtv_h) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, FALSE, &dsv_h) ||
	    wk_tex2d(c, 32, 32, 1, 1, 4, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv_d, &ms_d) ||
	    wk_tex2d(c, 32, 32, 1, 1, 1, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_RESOLVE_DEST, NULL, &res_d) ||
	    wk_tex2d(c, 32, 32, 1, 1, 4, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv_c, &ms_c))
		goto out;

	{
		D3D12_GRAPHICS_PIPELINE_STATE_DESC gd;
		D3D12_DEPTH_STENCIL_VIEW_DESC dsv;

		memset(&gd, 0, sizeof(gd));
		gd.pRootSignature = rs;
		gd.VS.pShaderBytecode = wk_vs_quad_z; gd.VS.BytecodeLength = sizeof(wk_vs_quad_z);
		gd.PS.pShaderBytecode = wk_ps_color_only; gd.PS.BytecodeLength = sizeof(wk_ps_color_only);
		gd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		gd.SampleMask = UINT_MAX;
		gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		gd.DepthStencilState.DepthEnable = TRUE;
		gd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
		gd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
		gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		gd.NumRenderTargets = 1;
		gd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		gd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
		gd.SampleDesc.Count = 4;
		WK_CHECK("pso_ms4", ID3D12Device_CreateGraphicsPipelineState(c->dev, &gd, &IID_ID3D12PipelineState, (void **)&pso));

		ID3D12Device_CreateRenderTargetView(c->dev, ms_c, NULL, wk_cpu(rtv_h, c->inc_rtv, 0));
		memset(&dsv, 0, sizeof(dsv));
		dsv.Format = DXGI_FORMAT_D32_FLOAT;
		dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
		ID3D12Device_CreateDepthStencilView(c->dev, ms_d, &dsv, wk_cpu(dsv_h, c->inc_dsv, 0));
	}

	if (wk_alloc_list(c, &al, &cl)) goto out;
	{
		D3D12_VIEWPORT vp = { 0, 0, 32, 32, 0, 1 };
		D3D12_RECT sc = { 0, 0, 32, 32 };
		D3D12_RECT reg = { 0, 0, 32, 32 };
		D3D12_CPU_DESCRIPTOR_HANDLE r0 = wk_cpu(rtv_h, c->inc_rtv, 0);
		D3D12_CPU_DESCRIPTOR_HANDLE d0 = wk_cpu(dsv_h, c->inc_dsv, 0);
		float push[8] = { -1.0f, -1.0f, 1.0f, 1.0f, 0.75f, 0, 0, 0 };

		ID3D12GraphicsCommandList4_ClearRenderTargetView(cl, r0, cv_c.Color, 0, NULL);
		ID3D12GraphicsCommandList4_ClearDepthStencilView(cl, d0, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, NULL);
		ID3D12GraphicsCommandList4_OMSetRenderTargets(cl, 1, &r0, FALSE, &d0);
		ID3D12GraphicsCommandList4_SetGraphicsRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso);
		ID3D12GraphicsCommandList4_RSSetViewports(cl, 1, &vp);
		ID3D12GraphicsCommandList4_RSSetScissorRects(cl, 1, &sc);
		ID3D12GraphicsCommandList4_IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 8, push, 0);
		ID3D12GraphicsCommandList4_DrawInstanced(cl, 6, 1, 0, 0);
		wk_barrier_tr(cl, ms_d, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
		ID3D12GraphicsCommandList4_ResolveSubresourceRegion(cl, res_d, 0, 0, 0, ms_d, 0, &reg,
								    DXGI_FORMAT_R32_FLOAT, D3D12_RESOLVE_MODE_MAX);
	}
	if (wk_run_list(c, cl, "depth_msaa_resolve")) goto out;

	raw = (UINT *)malloc(32u * 32u * 4u);
	if (!raw || wk_readback_tex2d_rgba8(c, res_d, D3D12_RESOURCE_STATE_RESOLVE_DEST, 32, 32, raw)) goto out;
	memcpy(&z, &raw[16 * 32 + 16], 4);
	printf("  depth_msaa_resolve: got_z=%.4f raw=0x%08x (exp 0.7500)\n", z, raw[16 * 32 + 16]);
	if (fabsf(z - 0.75f) > 0.01f)
		goto out;
	err = 0;
out:
	free(raw);
	WK_RELEASE(cl); WK_RELEASE(al);
	WK_RELEASE(ms_c); WK_RELEASE(res_d); WK_RELEASE(ms_d);
	WK_RELEASE(dsv_h); WK_RELEASE(rtv_h); WK_RELEASE(pso); WK_RELEASE(rs);
	return err;
}

/* Minimal standalone repro for missing Sponza geometry:
 * A 1 MiB placed index buffer at heap offset 0, with a smaller 64 KiB placed alias
 * created AFTER it at the identical heap offset 0 (same GPU VA!).
 * IASetIndexBuffer binds the whole 1 MiB parent at base offset 0 and draws with
 * StartIndexLocation > 64 KiB (256 KiB for R16_UINT, 512 KiB for R32_UINT). */
int wk_case_ib_placed_alias(struct wk_ctx *c)
{
	const UINT64 PARENT_SZ = 1024ull * 1024ull; /* 1 MiB */
	const UINT64 ALIAS_SZ = 64ull * 1024ull;    /* 64 KiB placed alias at offset 0 */
	const UINT64 OFF_U16 = 256ull * 1024ull;    /* 256 KiB -> StartIndexLocation = 131072 */
	const UINT64 OFF_U32 = 512ull * 1024ull;    /* 512 KiB -> StartIndexLocation = 131072 */

	ID3D12RootSignature *rs = NULL;
	ID3D12PipelineState *pso = NULL;
	ID3D12DescriptorHeap *heap = NULL, *smp_h = NULL, *rtv_h = NULL;
	ID3D12Heap *ib_heap = NULL;
	ID3D12Resource *parent_ib = NULL, *alias_64k = NULL;
	ID3D12Resource *up_u16 = NULL, *up_u32 = NULL;
	ID3D12Resource *vb_buf = NULL, *geom_buf = NULL, *inst_buf = NULL;
	ID3D12Resource *cb0 = NULL, *cb1 = NULL, *cb2 = NULL, *rt = NULL;
	ID3D12CommandAllocator *al = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	D3D12_CLEAR_VALUE cv = { DXGI_FORMAT_R8G8B8A8_UNORM, { .Color = { 0.05f, 0.05f, 0.05f, 1.0f } } };
	struct rp_frame_cb fcb;
	struct rp_cam_cb ccb;
	struct rp_extra_cb ecb;
	struct rp_geom geoms[4];
	struct rp_inst insts[4];
	/* 16 vertices (4 quadrants x 4 corners) */
	static const float verts[16 * 4] = {
		-0.95f,  0.05f, 0.5f, 1.0f,  -0.05f,  0.05f, 0.5f, 1.0f,
		-0.95f,  0.95f, 0.5f, 1.0f,  -0.05f,  0.95f, 0.5f, 1.0f,
		 0.05f,  0.05f, 0.5f, 1.0f,   0.95f,  0.05f, 0.5f, 1.0f,
		 0.05f,  0.95f, 0.5f, 1.0f,   0.95f,  0.95f, 0.5f, 1.0f,
		-0.95f, -0.95f, 0.5f, 1.0f,  -0.05f, -0.95f, 0.5f, 1.0f,
		-0.95f, -0.05f, 0.5f, 1.0f,  -0.05f, -0.05f, 0.5f, 1.0f,
		 0.05f, -0.95f, 0.5f, 1.0f,   0.95f, -0.95f, 0.5f, 1.0f,
		 0.05f, -0.05f, 0.5f, 1.0f,   0.95f, -0.05f, 0.5f, 1.0f,
	};
	static const uint16_t idx16_q0[6] = { 0, 1, 2, 2, 1, 3 };
	static const uint16_t idx16_q1[6] = { 4, 5, 6, 6, 5, 7 };
	static const uint32_t idx32_q2[6] = { 8, 9, 10, 10, 9, 11 };
	static const uint16_t idx16_q3[6] = { 12, 13, 14, 14, 13, 15 };
	UINT *rgba = NULL;
	char path[MAX_PATH];
	int i, err = 1;

	if (wk_make_rs_from_blob(c, wk_vs_pull_256m, sizeof(wk_vs_pull_256m), &rs) ||
	    make_gfx_pso(c, rs, wk_vs_pull_256m, sizeof(wk_vs_pull_256m),
			 wk_ps_pull_256m, sizeof(wk_ps_pull_256m),
			 DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_UNKNOWN, &pso) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64, TRUE, &heap) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 16, TRUE, &smp_h) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, FALSE, &rtv_h) ||
	    wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM,
		     D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv, &rt))
		goto out;

	{
		D3D12_HEAP_DESC hd;
		D3D12_RESOURCE_DESC rd;

		memset(&hd, 0, sizeof(hd));
		hd.SizeInBytes = 2ull * 1024ull * 1024ull;
		hd.Properties = wk_def_heap;
		hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
		hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
		WK_CHECK("CreateHeap(ib_heap)",
			 ID3D12Device_CreateHeap(c->dev, &hd, &IID_ID3D12Heap, (void **)&ib_heap));

		memset(&rd, 0, sizeof(rd));
		rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
		rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

		/* 1 MiB parent buffer at heap offset 0 */
		rd.Width = PARENT_SZ;
		WK_CHECK("CreatePlacedResource(parent_ib)",
			 ID3D12Device_CreatePlacedResource(c->dev, ib_heap, 0, &rd,
							   D3D12_RESOURCE_STATE_COPY_DEST, NULL,
							   &IID_ID3D12Resource, (void **)&parent_ib));

		/* Smaller 64 KiB alias buffer created AFTER parent at identical heap offset 0! */
		rd.Width = ALIAS_SZ;
		WK_CHECK("CreatePlacedResource(alias_64k)",
			 ID3D12Device_CreatePlacedResource(c->dev, ib_heap, 0, &rd,
							   D3D12_RESOURCE_STATE_COMMON, NULL,
							   &IID_ID3D12Resource, (void **)&alias_64k));
	}

	{
		uint16_t tmp16[18];
		memcpy(&tmp16[0], idx16_q0, 12);
		memcpy(&tmp16[6], idx16_q1, 12);
		memcpy(&tmp16[12], idx16_q3, 12);
		if (wk_upload_buf(c, tmp16, sizeof(tmp16), &up_u16) ||
		    wk_upload_buf(c, idx32_q2, sizeof(idx32_q2), &up_u32) ||
		    wk_upload_buf(c, verts, sizeof(verts), &vb_buf))
			goto out;
	}

	for (i = 0; i < 4; i++) {
		geoms[i] = (struct rp_geom){ 50, -1, 0u, (UINT)(i + 1) };
		memset(&insts[i], 0, sizeof(insts[i]));
		insts[i].row0[0] = 1.0f; insts[i].row1[1] = 1.0f; insts[i].row2[2] = 1.0f;
	}
	insts[0].color[0] = 0.90f; insts[0].color[1] = 0.15f; insts[0].color[2] = 0.15f; insts[0].color[3] = 1.0f; /* Q0 red */
	insts[1].color[0] = 0.15f; insts[1].color[1] = 0.90f; insts[1].color[2] = 0.15f; insts[1].color[3] = 1.0f; /* Q1 green */
	insts[2].color[0] = 0.15f; insts[2].color[1] = 0.30f; insts[2].color[2] = 0.95f; insts[2].color[3] = 1.0f; /* Q2 blue */
	insts[3].color[0] = 0.95f; insts[3].color[1] = 0.85f; insts[3].color[2] = 0.15f; insts[3].color[3] = 1.0f; /* Q3 yellow */

	memset(&fcb, 0, sizeof(fcb)); fcb.f_inst_buf = 48u; fcb.f_geom_buf = 49u;
	memset(&ccb, 0, sizeof(ccb)); ccb.vp[0] = ccb.vp[5] = ccb.vp[10] = ccb.vp[15] = 1.0f;
	memset(&ecb, 0, sizeof(ecb)); ecb.tint[0] = ecb.tint[1] = ecb.tint[2] = ecb.tint[3] = 1.0f;

	if (wk_upload_buf(c, geoms, sizeof(geoms), &geom_buf) ||
	    wk_upload_buf(c, insts, sizeof(insts), &inst_buf) ||
	    wk_upload_buf(c, &fcb, sizeof(fcb), &cb0) ||
	    wk_upload_buf(c, &ccb, sizeof(ccb), &cb1) ||
	    wk_upload_buf(c, &ecb, sizeof(ecb), &cb2))
		goto out;

	{
		D3D12_SHADER_RESOURCE_VIEW_DESC sv;
		D3D12_SAMPLER_DESC sd;

		ID3D12Device_CreateRenderTargetView(c->dev, rt, NULL, wk_cpu(rtv_h, c->inc_rtv, 0));

		memset(&sv, 0, sizeof(sv));
		sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		sv.Format = DXGI_FORMAT_UNKNOWN;
		sv.Buffer.NumElements = 4;
		sv.Buffer.StructureByteStride = sizeof(struct rp_inst);
		ID3D12Device_CreateShaderResourceView(c->dev, inst_buf, &sv, wk_cpu(heap, c->inc_srv, 48));
		sv.Buffer.StructureByteStride = sizeof(struct rp_geom);
		ID3D12Device_CreateShaderResourceView(c->dev, geom_buf, &sv, wk_cpu(heap, c->inc_srv, 49));
		sv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
		sv.Buffer.NumElements = 16;
		sv.Buffer.StructureByteStride = 0;
		ID3D12Device_CreateShaderResourceView(c->dev, vb_buf, &sv, wk_cpu(heap, c->inc_srv, 50));

		memset(&sd, 0, sizeof(sd));
		sd.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
		sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
		ID3D12Device_CreateSampler(c->dev, &sd, wk_cpu(smp_h, c->inc_smp, 0));
	}

	if (wk_alloc_list(c, &al, &cl)) goto out;
	{
		ID3D12DescriptorHeap *heaps[2] = { heap, smp_h };
		D3D12_VIEWPORT vp = { 0, 0, 64, 64, 0, 1 };
		D3D12_RECT sc = { 0, 0, 64, 64 };
		D3D12_CPU_DESCRIPTOR_HANDLE r0 = wk_cpu(rtv_h, c->inc_rtv, 0);
		D3D12_GPU_VIRTUAL_ADDRESS pva = ID3D12Resource_GetGPUVirtualAddress(parent_ib);
		D3D12_GPU_VIRTUAL_ADDRESS ava = ID3D12Resource_GetGPUVirtualAddress(alias_64k);
		D3D12_INDEX_BUFFER_VIEW ibv;
		UINT push[12] = { 0 };

		printf("  parent_va=0x%llx (1 MiB) alias_va=0x%llx (64 KiB)\n",
		       (unsigned long long)pva, (unsigned long long)ava);

		/* Copy indices into parent_ib: Q0@0, Q1@256K (u16), Q2@512K (u32), Q3@384K (u16) */
		ID3D12GraphicsCommandList4_CopyBufferRegion(cl, parent_ib, 0, up_u16, 0, 12);
		ID3D12GraphicsCommandList4_CopyBufferRegion(cl, parent_ib, OFF_U16, up_u16, 12, 12);
		ID3D12GraphicsCommandList4_CopyBufferRegion(cl, parent_ib, OFF_U32, up_u32, 0, 24);
		ID3D12GraphicsCommandList4_CopyBufferRegion(cl, parent_ib, 384ull * 1024ull, up_u16, 24, 12);
		wk_barrier_tr(cl, parent_ib, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDEX_BUFFER);

		ID3D12GraphicsCommandList4_ClearRenderTargetView(cl, r0, cv.Color, 0, NULL);
		ID3D12GraphicsCommandList4_OMSetRenderTargets(cl, 1, &r0, FALSE, NULL);
		ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 2, heaps);
		ID3D12GraphicsCommandList4_SetGraphicsRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso);
		ID3D12GraphicsCommandList4_SetGraphicsRootConstantBufferView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(cb0));
		ID3D12GraphicsCommandList4_SetGraphicsRootConstantBufferView(cl, 2, ID3D12Resource_GetGPUVirtualAddress(cb1));
		ID3D12GraphicsCommandList4_SetGraphicsRootConstantBufferView(cl, 3, ID3D12Resource_GetGPUVirtualAddress(cb2));
		ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 4, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 5, wk_gpu(smp_h, c->inc_smp, 0));
		ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 6, wk_gpu(smp_h, c->inc_smp, 0));
		ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 7, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_RSSetViewports(cl, 1, &vp);
		ID3D12GraphicsCommandList4_RSSetScissorRects(cl, 1, &sc);
		ID3D12GraphicsCommandList4_IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

		/* Bind WHOLE 1 MiB parent_ib at offset 0 (R16_UINT) */
		ibv.BufferLocation = pva;
		ibv.SizeInBytes = (UINT)PARENT_SZ;
		ibv.Format = DXGI_FORMAT_R16_UINT;
		ID3D12GraphicsCommandList4_IASetIndexBuffer(cl, &ibv);

		/* Q0 (red): StartIndexLocation = 0 (inside 64 KiB alias -> control) */
		push[0] = 0; push[1] = 0;
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 12, push, 0);
		ID3D12GraphicsCommandList4_DrawIndexedInstanced(cl, 6, 1, 0u, 0, 0);

		/* Q1 (green): StartIndexLocation = 131072 (byte offset 256 KiB > 64 KiB alias!) */
		push[0] = 1; push[1] = 1;
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 12, push, 0);
		ID3D12GraphicsCommandList4_DrawIndexedInstanced(cl, 6, 1, (UINT)(OFF_U16 / 2u), 0, 0);

		/* Q2 (blue): Bind WHOLE 1 MiB parent_ib at offset 0 (R32_UINT), StartIndexLocation = 131072 (512 KiB > 64 KiB!) */
		ibv.Format = DXGI_FORMAT_R32_UINT;
		ID3D12GraphicsCommandList4_IASetIndexBuffer(cl, &ibv);
		push[0] = 2; push[1] = 2;
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 12, push, 0);
		ID3D12GraphicsCommandList4_DrawIndexedInstanced(cl, 6, 1, (UINT)(OFF_U32 / 4u), 0, 0);

		/* Q3 (yellow): Bind parent_ib starting at +384 KiB (non-zero VA beyond alias -> control) */
		ibv.BufferLocation = pva + 384ull * 1024ull;
		ibv.SizeInBytes = 64u * 1024u;
		ibv.Format = DXGI_FORMAT_R16_UINT;
		ID3D12GraphicsCommandList4_IASetIndexBuffer(cl, &ibv);
		push[0] = 3; push[1] = 3;
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 12, push, 0);
		ID3D12GraphicsCommandList4_DrawIndexedInstanced(cl, 6, 1, 0u, 0, 0);
	}
	if (wk_run_list(c, cl, "ib_placed_alias")) goto out;

	rgba = (UINT *)malloc(64u * 64u * 4u);
	if (!rgba || wk_readback_tex2d_rgba8(c, rt, D3D12_RESOURCE_STATE_RENDER_TARGET, 64, 64, rgba)) goto out;
	wk_out_path(c, "ib_placed_alias", "ppm", path, sizeof(path));
	wk_write_ppm(path, 64, 64, rgba);

	{
		UINT q0 = rgba[16 * 64 + 16], q1 = rgba[16 * 64 + 48], q2 = rgba[48 * 64 + 16], q3 = rgba[48 * 64 + 48];
		bool ok0 = (q0 & 0xFF) > 200 && ((q0 >> 8) & 0xFF) < 60;
		bool ok1 = ((q1 >> 8) & 0xFF) > 200 && (q1 & 0xFF) < 60;
		bool ok2 = ((q2 >> 16) & 0xFF) > 200 && (q2 & 0xFF) < 60;
		bool ok3 = (q3 & 0xFF) > 200 && ((q3 >> 8) & 0xFF) > 190 && ((q3 >> 16) & 0xFF) < 60;

		printf("  Q0(base0 off=0    u16) [%s]: rgb=(%u,%u,%u)\n", ok0 ? "OK" : "DIFF", q0 & 255, (q0 >> 8) & 255, (q0 >> 16) & 255);
		printf("  Q1(base0 off=256K u16) [%s]: rgb=(%u,%u,%u)\n", ok1 ? "OK" : "DIFF", q1 & 255, (q1 >> 8) & 255, (q1 >> 16) & 255);
		printf("  Q2(base0 off=512K u32) [%s]: rgb=(%u,%u,%u)\n", ok2 ? "OK" : "DIFF", q2 & 255, (q2 >> 8) & 255, (q2 >> 16) & 255);
		printf("  Q3(base384K off=0 u16) [%s]: rgb=(%u,%u,%u)\n", ok3 ? "OK" : "DIFF", q3 & 255, (q3 >> 8) & 255, (q3 >> 16) & 255);
		if (!ok0 || !ok1 || !ok2 || !ok3)
			goto out;
	}
	err = 0;
out:
	free(rgba);
	WK_RELEASE(cl); WK_RELEASE(al);
	WK_RELEASE(rt); WK_RELEASE(cb2); WK_RELEASE(cb1); WK_RELEASE(cb0);
	WK_RELEASE(inst_buf); WK_RELEASE(geom_buf); WK_RELEASE(vb_buf);
	WK_RELEASE(up_u32); WK_RELEASE(up_u16);
	WK_RELEASE(alias_64k); WK_RELEASE(parent_ib); WK_RELEASE(ib_heap);
	WK_RELEASE(rtv_h); WK_RELEASE(smp_h); WK_RELEASE(heap);
	WK_RELEASE(pso); WK_RELEASE(rs);
	return err;
}
