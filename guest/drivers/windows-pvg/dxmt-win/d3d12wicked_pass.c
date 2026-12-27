// SPDX-License-Identifier: MIT
// Cases depth_rev_resolve, mrt_pass, and wave_ops for d3d12wicked.

#include "d3d12wicked.h"
#include "wicked/wicked_shaders.h"

static void set_quad_push(float *out, float x0, float y0, float x1, float y1,
			  float z, UINT id, UINT col, UINT mode)
{
	out[0] = x0; out[1] = y0; out[2] = x1; out[3] = y1; out[4] = z;
	memcpy(&out[5], &id, 4);
	memcpy(&out[6], &col, 4);
	memcpy(&out[7], &mode, 4);
}

int wk_case_depth_rev_resolve(struct wk_ctx *c)
{
	ID3D12RootSignature *rs = NULL;
	ID3D12PipelineState *pso_ms_hdr = NULL, *pso_ms_rgba = NULL, *pso_1x = NULL, *pso_comp = NULL;
	ID3D12DescriptorHeap *heap = NULL, *rtv_h = NULL, *dsv_h = NULL;
	ID3D12Resource *ms_hdr = NULL, *res_hdr = NULL, *ms_rgba = NULL, *res_rgba = NULL;
	ID3D12Resource *ms_d = NULL, *res_d = NULL, *d1x = NULL, *d1x_copy = NULL, *c1x = NULL;
	ID3D12Resource *vis = NULL, *sbuf = NULL;
	ID3D12CommandAllocator *al = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	D3D12_CLEAR_VALUE cv_d = { DXGI_FORMAT_D32_FLOAT, { .DepthStencil = { 0.0f, 0 } } };
	D3D12_CLEAR_VALUE cv_c = { DXGI_FORMAT_R11G11B10_FLOAT, { .Color = { 0.05f, 0.05f, 0.05f, 1.0f } } };
	D3D12_CLEAR_VALUE cv_r = { DXGI_FORMAT_R8G8B8A8_UNORM, { .Color = { 0.05f, 0.05f, 0.05f, 1.0f } } };
	UINT *rgba = NULL;
	float smp4[16];
	char path[MAX_PATH];
	int err = 1;

	if (wk_make_rs_from_blob(c, wk_vs_quad_z, sizeof(wk_vs_quad_z), &rs) ||
	    wk_make_cs_pso(c, rs, wk_cs_comp_pass, sizeof(wk_cs_comp_pass), &pso_comp) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, TRUE, &heap) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 8, FALSE, &rtv_h) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 4, FALSE, &dsv_h))
		goto out;

	{
		D3D12_GRAPHICS_PIPELINE_STATE_DESC gd;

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
		gd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL; /* reversed depth! */
		gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		gd.NumRenderTargets = 1;
		gd.DSVFormat = DXGI_FORMAT_D32_FLOAT;

		gd.RTVFormats[0] = DXGI_FORMAT_R11G11B10_FLOAT; gd.SampleDesc.Count = 4;
		WK_CHECK("pso_ms_hdr", ID3D12Device_CreateGraphicsPipelineState(c->dev, &gd, &IID_ID3D12PipelineState, (void **)&pso_ms_hdr));
		gd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM; gd.SampleDesc.Count = 4;
		WK_CHECK("pso_ms_rgba", ID3D12Device_CreateGraphicsPipelineState(c->dev, &gd, &IID_ID3D12PipelineState, (void **)&pso_ms_rgba));
		gd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM; gd.SampleDesc.Count = 1;
		WK_CHECK("pso_1x", ID3D12Device_CreateGraphicsPipelineState(c->dev, &gd, &IID_ID3D12PipelineState, (void **)&pso_1x));
	}

	if (wk_tex2d(c, 64, 64, 1, 1, 4, DXGI_FORMAT_R11G11B10_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv_c, &ms_hdr) ||
	    wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R11G11B10_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_RESOLVE_DEST, NULL, &res_hdr) ||
	    wk_tex2d(c, 64, 64, 1, 1, 4, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv_r, &ms_rgba) ||
	    wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_RESOLVE_DEST, NULL, &res_rgba) ||
	    wk_tex2d(c, 64, 64, 1, 1, 4, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv_d, &ms_d) ||
	    wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_RESOLVE_DEST, &cv_d, &res_d) ||
	    wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv_d, &d1x) ||
	    wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_COPY_DEST, &cv_d, &d1x_copy) ||
	    wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv_r, &c1x) ||
	    wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &vis) ||
	    wk_buf(c, &wk_def_heap, 256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &sbuf))
		goto out;

	{
		D3D12_DEPTH_STENCIL_VIEW_DESC dsv;
		D3D12_SHADER_RESOURCE_VIEW_DESC sv;
		D3D12_UNORDERED_ACCESS_VIEW_DESC uv;

		ID3D12Device_CreateRenderTargetView(c->dev, ms_hdr, NULL, wk_cpu(rtv_h, c->inc_rtv, 0));
		ID3D12Device_CreateRenderTargetView(c->dev, ms_rgba, NULL, wk_cpu(rtv_h, c->inc_rtv, 1));
		ID3D12Device_CreateRenderTargetView(c->dev, c1x, NULL, wk_cpu(rtv_h, c->inc_rtv, 2));

		memset(&dsv, 0, sizeof(dsv));
		dsv.Format = DXGI_FORMAT_D32_FLOAT;
		dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
		ID3D12Device_CreateDepthStencilView(c->dev, ms_d, &dsv, wk_cpu(dsv_h, c->inc_dsv, 0));
		dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
		ID3D12Device_CreateDepthStencilView(c->dev, d1x, &dsv, wk_cpu(dsv_h, c->inc_dsv, 1));

		/* SRV table t0..t5 = slots 0..5, UAV u0..u3 = slots 6..9 */
		memset(&sv, 0, sizeof(sv));
		sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		sv.Texture2D.MipLevels = 1;
		sv.Format = DXGI_FORMAT_R32_FLOAT;
		ID3D12Device_CreateShaderResourceView(c->dev, d1x_copy, &sv, wk_cpu(heap, c->inc_srv, 0));
		sv.Format = DXGI_FORMAT_R11G11B10_FLOAT;
		ID3D12Device_CreateShaderResourceView(c->dev, res_hdr, &sv, wk_cpu(heap, c->inc_srv, 1));
		sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		ID3D12Device_CreateShaderResourceView(c->dev, res_rgba, &sv, wk_cpu(heap, c->inc_srv, 4));
		sv.Format = DXGI_FORMAT_R32_FLOAT;
		ID3D12Device_CreateShaderResourceView(c->dev, res_d, &sv, wk_cpu(heap, c->inc_srv, 5));

		memset(&uv, 0, sizeof(uv));
		uv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		ID3D12Device_CreateUnorderedAccessView(c->dev, vis, NULL, &uv, wk_cpu(heap, c->inc_srv, 6));
		memset(&uv, 0, sizeof(uv));
		uv.Format = DXGI_FORMAT_R32_TYPELESS;
		uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uv.Buffer.NumElements = 64; uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
		ID3D12Device_CreateUnorderedAccessView(c->dev, sbuf, NULL, &uv, wk_cpu(heap, c->inc_srv, 7));
	}

	if (wk_alloc_list(c, &al, &cl)) goto out;
	{
		D3D12_VIEWPORT vp = { 0, 0, 64, 64, 0, 1 };
		D3D12_RECT sc = { 0, 0, 64, 64 };
		D3D12_RECT reg = { 8, 8, 56, 56 };
		float p_far[8], p_near[8], p_mid[8], p_zero[8];
		D3D12_CPU_DESCRIPTOR_HANDLE r0 = wk_cpu(rtv_h, c->inc_rtv, 0);
		D3D12_CPU_DESCRIPTOR_HANDLE r1 = wk_cpu(rtv_h, c->inc_rtv, 1);
		D3D12_CPU_DESCRIPTOR_HANDLE r2 = wk_cpu(rtv_h, c->inc_rtv, 2);
		D3D12_CPU_DESCRIPTOR_HANDLE d0 = wk_cpu(dsv_h, c->inc_dsv, 0);
		D3D12_CPU_DESCRIPTOR_HANDLE d1 = wk_cpu(dsv_h, c->inc_dsv, 1);

		/* Reversed depth: far=0.2 (blue), near=0.8 (green), mid=0.5 (red). Green must win! */
		set_quad_push(p_far,  -0.9f, -0.9f, 0.9f, 0.9f, 0.2f, 0, 0xFFDC3220u, 0);
		set_quad_push(p_near, -0.7f, -0.7f, 0.7f, 0.7f, 0.8f, 0, 0xFF28E632u, 0);
		set_quad_push(p_mid,  -0.8f, -0.8f, 0.8f, 0.8f, 0.5f, 0, 0xFF2028E6u, 0);
		memset(p_zero, 0, sizeof(p_zero));

		ID3D12GraphicsCommandList4_SetGraphicsRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_RSSetViewports(cl, 1, &vp);
		ID3D12GraphicsCommandList4_RSSetScissorRects(cl, 1, &sc);
		ID3D12GraphicsCommandList4_IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

		/* Pass A: 4x MSAA R11G11B10_FLOAT + 4x MSAA D32_FLOAT */
		ID3D12GraphicsCommandList4_ClearRenderTargetView(cl, r0, cv_c.Color, 0, NULL);
		ID3D12GraphicsCommandList4_ClearDepthStencilView(cl, d0, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, NULL);
		ID3D12GraphicsCommandList4_OMSetRenderTargets(cl, 1, &r0, FALSE, &d0);
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_ms_hdr);
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 8, p_far, 0);
		ID3D12GraphicsCommandList4_DrawInstanced(cl, 6, 1, 0, 0);
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 8, p_near, 0);
		ID3D12GraphicsCommandList4_DrawInstanced(cl, 6, 1, 0, 0);
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 8, p_mid, 0);
		ID3D12GraphicsCommandList4_DrawInstanced(cl, 6, 1, 0, 0);

		/* Pass B: 4x MSAA RGBA8 + same 4x MSAA D32_FLOAT (re-cleared) */
		ID3D12GraphicsCommandList4_ClearRenderTargetView(cl, r1, cv_r.Color, 0, NULL);
		ID3D12GraphicsCommandList4_ClearDepthStencilView(cl, d0, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, NULL);
		ID3D12GraphicsCommandList4_OMSetRenderTargets(cl, 1, &r1, FALSE, &d0);
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_ms_rgba);
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 8, p_far, 0);
		ID3D12GraphicsCommandList4_DrawInstanced(cl, 6, 1, 0, 0);
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 8, p_near, 0);
		ID3D12GraphicsCommandList4_DrawInstanced(cl, 6, 1, 0, 0);
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 8, p_mid, 0);
		ID3D12GraphicsCommandList4_DrawInstanced(cl, 6, 1, 0, 0);

		/* Pass C: 1x RGBA8 + 1x D32_FLOAT for CopyResource depth copy */
		ID3D12GraphicsCommandList4_ClearRenderTargetView(cl, r2, cv_r.Color, 0, NULL);
		ID3D12GraphicsCommandList4_ClearDepthStencilView(cl, d1, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, NULL);
		ID3D12GraphicsCommandList4_OMSetRenderTargets(cl, 1, &r2, FALSE, &d1);
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_1x);
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 8, p_far, 0);
		ID3D12GraphicsCommandList4_DrawInstanced(cl, 6, 1, 0, 0);
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 8, p_near, 0);
		ID3D12GraphicsCommandList4_DrawInstanced(cl, 6, 1, 0, 0);
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 8, p_mid, 0);
		ID3D12GraphicsCommandList4_DrawInstanced(cl, 6, 1, 0, 0);

		/* Region resolves + depth copy */
		wk_barrier_tr(cl, ms_hdr,  D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
		wk_barrier_tr(cl, ms_rgba, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
		wk_barrier_tr(cl, ms_d,    D3D12_RESOURCE_STATE_DEPTH_WRITE,   D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
		wk_barrier_tr(cl, d1x,     D3D12_RESOURCE_STATE_DEPTH_WRITE,   D3D12_RESOURCE_STATE_COPY_SOURCE);

		ID3D12GraphicsCommandList4_ResolveSubresourceRegion(cl, res_hdr, 0, 8, 8, ms_hdr, 0, &reg,
								    DXGI_FORMAT_R11G11B10_FLOAT, D3D12_RESOLVE_MODE_AVERAGE);
		ID3D12GraphicsCommandList4_ResolveSubresourceRegion(cl, res_rgba, 0, 8, 8, ms_rgba, 0, &reg,
								    DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOLVE_MODE_AVERAGE);
		ID3D12GraphicsCommandList4_ResolveSubresourceRegion(cl, res_d, 0, 8, 8, ms_d, 0, &reg,
								    DXGI_FORMAT_R32_FLOAT, D3D12_RESOLVE_MODE_MAX);
		ID3D12GraphicsCommandList4_CopyResource(cl, d1x_copy, d1x);

		wk_barrier_tr(cl, res_hdr,  D3D12_RESOURCE_STATE_RESOLVE_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		wk_barrier_tr(cl, res_rgba, D3D12_RESOURCE_STATE_RESOLVE_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		wk_barrier_tr(cl, res_d,    D3D12_RESOURCE_STATE_RESOLVE_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		wk_barrier_tr(cl, d1x_copy, D3D12_RESOURCE_STATE_COPY_DEST,    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

		/* Composite all 4 into vis */
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_comp);
		ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 1, &heap);
		ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 0, 8, p_zero, 0);
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 1, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_Dispatch(cl, 8, 8, 1);
		wk_barrier_uav(cl, vis);
		wk_barrier_uav(cl, sbuf);
	}
	if (wk_run_list(c, cl, "depth_rev_resolve")) goto out;

	rgba = (UINT *)malloc(64u * 64u * 4u);
	if (!rgba || wk_readback_tex2d_rgba8(c, vis, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 64, 64, rgba))
		goto out;
	if (wk_readback_buf(c, sbuf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, sizeof(smp4), smp4))
		goto out;
	wk_out_path(c, "depth_rev_resolve", "ppm", path, sizeof(path));
	wk_write_ppm(path, 64, 64, rgba);
	{
		bool ok_q0 = smp4[1] > 0.65f && smp4[0] < 0.25f;          /* resolved R11G11B10F green won! */
		bool ok_q1 = fabsf(smp4[4] - 0.8f) < 0.03f;               /* copied D32_FLOAT == 0.8 */
		bool ok_q2 = smp4[9] > 0.65f && smp4[8] < 0.25f;          /* resolved RGBA8 green won! */
		bool ok_q3 = fabsf(smp4[12] - 0.8f) < 0.03f;              /* resolved MSAA D32_FLOAT == 0.8 */

		printf("  res_hdr=(%.2f,%.2f,%.2f) copy_d=%.3f(exp 0.8) res_rgba=(%.2f,%.2f,%.2f) res_d=%.3f(exp 0.8)\n",
		       smp4[0], smp4[1], smp4[2], smp4[4], smp4[8], smp4[9], smp4[10], smp4[12]);
		if (!ok_q0 || !ok_q1 || !ok_q2 || !ok_q3)
			goto out;
	}
	err = 0;
out:
	free(rgba);
	WK_RELEASE(cl); WK_RELEASE(al);
	WK_RELEASE(sbuf); WK_RELEASE(vis); WK_RELEASE(c1x); WK_RELEASE(d1x_copy); WK_RELEASE(d1x);
	WK_RELEASE(res_d); WK_RELEASE(ms_d); WK_RELEASE(res_rgba); WK_RELEASE(ms_rgba);
	WK_RELEASE(res_hdr); WK_RELEASE(ms_hdr);
	WK_RELEASE(dsv_h); WK_RELEASE(rtv_h); WK_RELEASE(heap);
	WK_RELEASE(pso_comp); WK_RELEASE(pso_1x); WK_RELEASE(pso_ms_rgba); WK_RELEASE(pso_ms_hdr);
	WK_RELEASE(rs);
	return err;
}

int wk_case_mrt_pass(struct wk_ctx *c)
{
	ID3D12RootSignature *rs = NULL;
	ID3D12PipelineState *pso_mrt = NULL, *pso_fill = NULL, *pso_comp = NULL;
	ID3D12DescriptorHeap *heap = NULL, *rtv_h = NULL, *dsv_h = NULL;
	ID3D12Heap *alias_heap = NULL;
	ID3D12Resource *rt0 = NULL, *rt1 = NULL, *rt2 = NULL, *rt3 = NULL, *dsv_t = NULL;
	ID3D12Resource *al_u32 = NULL, *al_hdr = NULL, *vis = NULL, *sbuf = NULL;
	ID3D12CommandAllocator *al = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	D3D12_CLEAR_VALUE cv0 = { DXGI_FORMAT_R11G11B10_FLOAT, { .Color = { 0, 0, 0, 1 } } };
	D3D12_CLEAR_VALUE cv1 = { DXGI_FORMAT_R32_UINT, { .Color = { 0, 0, 0, 0 } } };
	D3D12_CLEAR_VALUE cv2 = { DXGI_FORMAT_R16G16_FLOAT, { .Color = { 0, 0, 0, 0 } } };
	D3D12_CLEAR_VALUE cv3 = { DXGI_FORMAT_R10G10B10A2_UNORM, { .Color = { 0, 0, 0, 1 } } };
	D3D12_CLEAR_VALUE cvd = { DXGI_FORMAT_D32_FLOAT, { .DepthStencil = { 0.0f, 0 } } };
	UINT *rgba = NULL;
	float smp4[16];
	char path[MAX_PATH];
	int err = 1;

	if (wk_make_rs_from_blob(c, wk_vs_quad_z, sizeof(wk_vs_quad_z), &rs) ||
	    wk_make_cs_pso(c, rs, wk_cs_fill_alias, sizeof(wk_cs_fill_alias), &pso_fill) ||
	    wk_make_cs_pso(c, rs, wk_cs_comp_pass, sizeof(wk_cs_comp_pass), &pso_comp) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, TRUE, &heap) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 8, FALSE, &rtv_h) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 4, FALSE, &dsv_h))
		goto out;

	{
		D3D12_GRAPHICS_PIPELINE_STATE_DESC gd;
		int i;

		memset(&gd, 0, sizeof(gd));
		gd.pRootSignature = rs;
		gd.VS.pShaderBytecode = wk_vs_quad_z; gd.VS.BytecodeLength = sizeof(wk_vs_quad_z);
		gd.PS.pShaderBytecode = wk_ps_mrt4;   gd.PS.BytecodeLength = sizeof(wk_ps_mrt4);
		for (i = 0; i < 4; i++)
			gd.BlendState.RenderTarget[i].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		gd.SampleMask = UINT_MAX;
		gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		gd.DepthStencilState.DepthEnable = TRUE;
		gd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
		gd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
		gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		gd.NumRenderTargets = 4;
		gd.RTVFormats[0] = DXGI_FORMAT_R11G11B10_FLOAT;
		gd.RTVFormats[1] = DXGI_FORMAT_R32_UINT;
		gd.RTVFormats[2] = DXGI_FORMAT_R16G16_FLOAT;
		gd.RTVFormats[3] = DXGI_FORMAT_R10G10B10A2_UNORM;
		gd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
		gd.SampleDesc.Count = 1;
		WK_CHECK("pso_mrt4", ID3D12Device_CreateGraphicsPipelineState(c->dev, &gd, &IID_ID3D12PipelineState, (void **)&pso_mrt));
	}

	if (wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R11G11B10_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv0, &rt0) ||
	    wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R32_UINT,        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv1, &rt1) ||
	    wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R16G16_FLOAT,    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv2, &rt2) ||
	    wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R10G10B10A2_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv3, &rt3) ||
	    wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R32_TYPELESS,    D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cvd, &dsv_t) ||
	    wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM,  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &vis) ||
	    wk_buf(c, &wk_def_heap, 256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &sbuf))
		goto out;

	/* Aliased placed textures in one heap (rtPrimitiveID R32_UINT <-> rtPostprocess R11G11B10_FLOAT) */
	{
		D3D12_HEAP_DESC hd;
		D3D12_RESOURCE_DESC td;

		memset(&hd, 0, sizeof(hd));
		hd.SizeInBytes = 256u * 1024u;
		hd.Properties = wk_def_heap;
		hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
		hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES;
		/* Try ALLOW_ALL_BUFFERS_AND_TEXTURES (Tier 2) or RT_DS; UAV needs ALLOW_UNORDERED_ACCESS */
		hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES;
		/* Use ALLOW_ALL_BUFFERS_AND_TEXTURES so RT+UAV placed textures both work (Tier 2 heap) */
		hd.Flags = D3D12_HEAP_FLAG_NONE;
		WK_CHECK("alias heap", ID3D12Device_CreateHeap(c->dev, &hd, &IID_ID3D12Heap, (void **)&alias_heap));

		memset(&td, 0, sizeof(td));
		td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		td.Width = 64; td.Height = 64; td.DepthOrArraySize = 1; td.MipLevels = 1;
		td.SampleDesc.Count = 1;
		td.Format = DXGI_FORMAT_R32_UINT;
		td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		WK_CHECK("al_u32", ID3D12Device_CreatePlacedResource(c->dev, alias_heap, 0, &td,
			D3D12_RESOURCE_STATE_RENDER_TARGET, &cv1, &IID_ID3D12Resource, (void **)&al_u32));
		td.Format = DXGI_FORMAT_R11G11B10_FLOAT;
		WK_CHECK("al_hdr", ID3D12Device_CreatePlacedResource(c->dev, alias_heap, 0, &td,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &cv0, &IID_ID3D12Resource, (void **)&al_hdr));
	}

	{
		D3D12_DEPTH_STENCIL_VIEW_DESC dsv;
		D3D12_SHADER_RESOURCE_VIEW_DESC sv;
		D3D12_UNORDERED_ACCESS_VIEW_DESC uv;

		ID3D12Device_CreateRenderTargetView(c->dev, rt0, NULL, wk_cpu(rtv_h, c->inc_rtv, 0));
		ID3D12Device_CreateRenderTargetView(c->dev, rt1, NULL, wk_cpu(rtv_h, c->inc_rtv, 1));
		ID3D12Device_CreateRenderTargetView(c->dev, rt2, NULL, wk_cpu(rtv_h, c->inc_rtv, 2));
		ID3D12Device_CreateRenderTargetView(c->dev, rt3, NULL, wk_cpu(rtv_h, c->inc_rtv, 3));
		memset(&dsv, 0, sizeof(dsv));
		dsv.Format = DXGI_FORMAT_D32_FLOAT; dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
		ID3D12Device_CreateDepthStencilView(c->dev, dsv_t, &dsv, wk_cpu(dsv_h, c->inc_dsv, 0));

		memset(&sv, 0, sizeof(sv));
		sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sv.Texture2D.MipLevels = 1;
		sv.Format = DXGI_FORMAT_R11G11B10_FLOAT; ID3D12Device_CreateShaderResourceView(c->dev, rt0, &sv, wk_cpu(heap, c->inc_srv, 1));
		sv.Format = DXGI_FORMAT_R32_UINT;        ID3D12Device_CreateShaderResourceView(c->dev, rt1, &sv, wk_cpu(heap, c->inc_srv, 2));
		sv.Format = DXGI_FORMAT_R16G16_FLOAT;    ID3D12Device_CreateShaderResourceView(c->dev, rt2, &sv, wk_cpu(heap, c->inc_srv, 3));
		sv.Format = DXGI_FORMAT_R10G10B10A2_UNORM; ID3D12Device_CreateShaderResourceView(c->dev, rt3, &sv, wk_cpu(heap, c->inc_srv, 4));
		sv.Format = DXGI_FORMAT_R11G11B10_FLOAT; ID3D12Device_CreateShaderResourceView(c->dev, al_hdr, &sv, wk_cpu(heap, c->inc_srv, 5));

		memset(&uv, 0, sizeof(uv));
		uv.Format = DXGI_FORMAT_R8G8B8A8_UNORM; uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		ID3D12Device_CreateUnorderedAccessView(c->dev, vis, NULL, &uv, wk_cpu(heap, c->inc_srv, 6));
		uv.Format = DXGI_FORMAT_R11G11B10_FLOAT;
		ID3D12Device_CreateUnorderedAccessView(c->dev, al_hdr, NULL, &uv, wk_cpu(heap, c->inc_srv, 8));
		memset(&uv, 0, sizeof(uv));
		uv.Format = DXGI_FORMAT_R32_TYPELESS; uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uv.Buffer.NumElements = 64; uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
		ID3D12Device_CreateUnorderedAccessView(c->dev, sbuf, NULL, &uv, wk_cpu(heap, c->inc_srv, 7));
	}

	if (wk_alloc_list(c, &al, &cl)) goto out;
	{
		D3D12_RENDER_PASS_RENDER_TARGET_DESC rp_rt[4];
		D3D12_RENDER_PASS_DEPTH_STENCIL_DESC rp_ds;
		D3D12_VIEWPORT vp = { 0, 0, 64, 64, 0, 1 };
		D3D12_RECT sc = { 0, 0, 64, 64 };
		float p1[8], p2[8], pc[8];
		int i;

		memset(rp_rt, 0, sizeof(rp_rt));
		for (i = 0; i < 4; i++) {
			rp_rt[i].cpuDescriptor = wk_cpu(rtv_h, c->inc_rtv, (UINT)i);
			rp_rt[i].BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR;
			rp_rt[i].EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
		}
		rp_rt[0].BeginningAccess.Clear.ClearValue = cv0;
		rp_rt[1].BeginningAccess.Clear.ClearValue = cv1;
		rp_rt[2].BeginningAccess.Clear.ClearValue = cv2;
		rp_rt[3].BeginningAccess.Clear.ClearValue = cv3;
		memset(&rp_ds, 0, sizeof(rp_ds));
		rp_ds.cpuDescriptor = wk_cpu(dsv_h, c->inc_dsv, 0);
		rp_ds.DepthBeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR;
		rp_ds.DepthBeginningAccess.Clear.ClearValue = cvd;
		rp_ds.DepthEndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
		rp_ds.StencilBeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_NO_ACCESS;
		rp_ds.StencilEndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_NO_ACCESS;

		/* Pass 1: BeginRenderPass CLEAR + draw background quad */
		ID3D12GraphicsCommandList4_BeginRenderPass(cl, 4, rp_rt, &rp_ds, D3D12_RENDER_PASS_FLAG_NONE);
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_mrt);
		ID3D12GraphicsCommandList4_SetGraphicsRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_RSSetViewports(cl, 1, &vp);
		ID3D12GraphicsCommandList4_RSSetScissorRects(cl, 1, &sc);
		ID3D12GraphicsCommandList4_IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		set_quad_push(p1, -1.0f, -1.0f, 1.0f, 1.0f, 0.3f, 0x004080C0u, 0xFF50A0E0u, 0);
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 8, p1, 0);
		ID3D12GraphicsCommandList4_DrawInstanced(cl, 6, 1, 0, 0);
		ID3D12GraphicsCommandList4_EndRenderPass(cl);

		/* Pass 2: BeginRenderPass PRESERVE (load!) + draw closer center quad (z=0.7 > 0.3) */
		for (i = 0; i < 4; i++)
			rp_rt[i].BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE;
		rp_ds.DepthBeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE;
		ID3D12GraphicsCommandList4_BeginRenderPass(cl, 4, rp_rt, &rp_ds, D3D12_RENDER_PASS_FLAG_NONE);
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_mrt);
		ID3D12GraphicsCommandList4_SetGraphicsRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_RSSetViewports(cl, 1, &vp);
		ID3D12GraphicsCommandList4_RSSetScissorRects(cl, 1, &sc);
		ID3D12GraphicsCommandList4_IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		set_quad_push(p2, -0.5f, -0.5f, 0.5f, 0.5f, 0.7f, 0x00C85028u, 0xFF40D080u, 0);
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 8, p2, 0);
		ID3D12GraphicsCommandList4_DrawInstanced(cl, 6, 1, 0, 0);
		ID3D12GraphicsCommandList4_EndRenderPass(cl);

		/* Aliased placed texture transition: al_u32 -> aliasing barrier -> al_hdr compute UAV fill */
		wk_barrier_alias(cl, al_u32, al_hdr);
		ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 1, &heap);
		ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 1, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_fill);
		ID3D12GraphicsCommandList4_Dispatch(cl, 8, 8, 1);

		wk_barrier_tr(cl, rt0,    D3D12_RESOURCE_STATE_RENDER_TARGET,    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		wk_barrier_tr(cl, rt1,    D3D12_RESOURCE_STATE_RENDER_TARGET,    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		wk_barrier_tr(cl, rt2,    D3D12_RESOURCE_STATE_RENDER_TARGET,    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		wk_barrier_tr(cl, rt3,    D3D12_RESOURCE_STATE_RENDER_TARGET,    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		wk_barrier_tr(cl, al_hdr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

		set_quad_push(pc, 0, 0, 0, 0, 0, 0, 0, 1); /* mode=1 -> MRT composite */
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_comp);
		ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 0, 8, pc, 0);
		ID3D12GraphicsCommandList4_Dispatch(cl, 8, 8, 1);
		wk_barrier_uav(cl, vis);
		wk_barrier_uav(cl, sbuf);
	}
	if (wk_run_list(c, cl, "mrt_pass")) goto out;

	rgba = (UINT *)malloc(64u * 64u * 4u);
	if (!rgba || wk_readback_tex2d_rgba8(c, vis, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 64, 64, rgba))
		goto out;
	if (wk_readback_buf(c, sbuf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, sizeof(smp4), smp4))
		goto out;
	wk_out_path(c, "mrt_pass", "ppm", path, sizeof(path));
	wk_write_ppm(path, 64, 64, rgba);
	{
		bool ok = smp4[1] > 0.55f && smp4[4] > 0.12f && smp4[6] > 0.70f &&
			  smp4[8] > 0.40f && smp4[13] > 0.55f && smp4[14] > 0.55f;

		printf("  RT0=(%.2f,%.2f,%.2f) RT1_id=(%.2f,%.2f,%.2f) RT2_vel=(%.2f,%.2f) RT3+alias=(%.2f,%.2f,%.2f)\n",
		       smp4[0], smp4[1], smp4[2], smp4[4], smp4[5], smp4[6],
		       smp4[8], smp4[9], smp4[12], smp4[13], smp4[14]);
		if (!ok)
			goto out;
	}
	err = 0;
out:
	free(rgba);
	WK_RELEASE(cl); WK_RELEASE(al);
	WK_RELEASE(sbuf); WK_RELEASE(vis); WK_RELEASE(al_hdr); WK_RELEASE(al_u32); WK_RELEASE(alias_heap);
	WK_RELEASE(dsv_t); WK_RELEASE(rt3); WK_RELEASE(rt2); WK_RELEASE(rt1); WK_RELEASE(rt0);
	WK_RELEASE(dsv_h); WK_RELEASE(rtv_h); WK_RELEASE(heap);
	WK_RELEASE(pso_comp); WK_RELEASE(pso_fill); WK_RELEASE(pso_mrt);
	WK_RELEASE(rs);
	return err;
}

int wk_case_wave_ops(struct wk_ctx *c)
{
	ID3D12RootSignature *rs = NULL;
	ID3D12PipelineState *pso = NULL;
	ID3D12DescriptorHeap *heap = NULL;
	ID3D12Resource *vis = NULL, *buf = NULL;
	ID3D12CommandAllocator *al = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	uint32_t rb[64 * 8];
	UINT *rgba = NULL;
	char path[MAX_PATH];
	int bad = 0;
	UINT gi;
	int err = 1;

	if (wk_make_rs_from_blob(c, wk_cs_wave_ops, sizeof(wk_cs_wave_ops), &rs) ||
	    wk_make_cs_pso(c, rs, wk_cs_wave_ops, sizeof(wk_cs_wave_ops), &pso) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, TRUE, &heap) ||
	    wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM,
		     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &vis) ||
	    wk_buf(c, &wk_def_heap, sizeof(rb), D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &buf))
		goto out;

	{
		D3D12_UNORDERED_ACCESS_VIEW_DESC uv;

		memset(&uv, 0, sizeof(uv));
		uv.Format = DXGI_FORMAT_R8G8B8A8_UNORM; uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		ID3D12Device_CreateUnorderedAccessView(c->dev, vis, NULL, &uv, wk_cpu(heap, c->inc_srv, 6));
		memset(&uv, 0, sizeof(uv));
		uv.Format = DXGI_FORMAT_R32_TYPELESS; uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uv.Buffer.NumElements = 64 * 8; uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
		ID3D12Device_CreateUnorderedAccessView(c->dev, buf, NULL, &uv, wk_cpu(heap, c->inc_srv, 7));
	}

	if (wk_alloc_list(c, &al, &cl)) goto out;
	ID3D12GraphicsCommandList4_SetPipelineState(cl, pso);
	ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
	ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 1, &heap);
	ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 1, wk_gpu(heap, c->inc_srv, 0));
	ID3D12GraphicsCommandList4_Dispatch(cl, 8, 8, 1);
	wk_barrier_uav(cl, vis);
	wk_barrier_uav(cl, buf);
	if (wk_run_list(c, cl, "wave_ops")) goto out;

	if (wk_readback_buf(c, buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, sizeof(rb), rb)) goto out;
	rgba = (UINT *)malloc(64u * 64u * 4u);
	if (!rgba || wk_readback_tex2d_rgba8(c, vis, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 64, 64, rgba))
		goto out;
	wk_out_path(c, "wave_ops", "ppm", path, sizeof(path));
	wk_write_ppm(path, 64, 64, rgba);

	for (gi = 0; gi < 64; gi++) {
		uint32_t gmask = rb[gi * 8 + 0];
		float qmin;
		uint32_t psum = rb[gi * 8 + 2], asum = rb[gi * 8 + 3];
		uint32_t bal = rb[gi * 8 + 4], fval = rb[gi * 8 + 5];
		uint32_t wcnt = rb[gi * 8 + 6], qxy = rb[gi * 8 + 7];
		uint32_t qx = qxy & 0xFFu, qy = (qxy >> 8) & 0xFFu;
		uint32_t bx = qx & ~1u, by = qy & ~1u;
		float exp_qmin = (float)(bx + by * 8u + 1u) / 64.0f;
		uint32_t exp_bal = (wcnt >= 32u) ? 0x55555555u : ((1u << wcnt) - 1u) & 0x55555555u;

		memcpy(&qmin, &rb[gi * 8 + 1], 4);
		if (gmask != 0xFFu || fabsf(qmin - exp_qmin) > 1e-4f ||
		    wcnt == 0u || asum != wcnt || psum >= wcnt ||
		    bal != exp_bal || fval != (gi - (gi % wcnt)) + 10u) {
			if (bad < 4)
				printf("  DIFF gi=%u mask=0x%x qmin=%.4f(exp %.4f) psum=%u asum=%u wcnt=%u bal=0x%x(exp 0x%x) fval=%u\n",
				       gi, gmask, qmin, exp_qmin, psum, asum, wcnt, bal, exp_bal, fval);
			bad++;
		}
	}
	printf("  wave_ops: wcnt=%u g_bin_mask=0x%x bad_lanes=%d/64\n", rb[6], rb[0], bad);
	if (bad)
		goto out;
	err = 0;
out:
	free(rgba);
	WK_RELEASE(cl); WK_RELEASE(al);
	WK_RELEASE(buf); WK_RELEASE(vis);
	WK_RELEASE(heap);
	WK_RELEASE(pso); WK_RELEASE(rs);
	return err;
}

int wk_case_d32s8_passes(struct wk_ctx *c)
{
	static const char *const qname[4] = {
		"rp_stencil_ge",
		"rp_stencil_eq",
		"rp_nostencil_eq",
		"om_stencil_eq"
	};
	ID3D12RootSignature *rs = NULL;
	ID3D12PipelineState *pso_pre_st = NULL, *pso_pre_nost = NULL;
	ID3D12PipelineState *pso_tri_ge = NULL, *pso_tri_eq = NULL, *pso_sky = NULL, *pso_comp = NULL;
	ID3D12DescriptorHeap *heap = NULL, *rtv_h = NULL, *dsv_h = NULL;
	ID3D12Resource *d32s8 = NULL, *rt_id = NULL, *rt_hdr = NULL, *vis = NULL, *sbuf = NULL;
	D3D12_CLEAR_VALUE cv_ds = { DXGI_FORMAT_D32_FLOAT_S8X24_UINT, { .DepthStencil = { 0.0f, 0 } } };
	D3D12_CLEAR_VALUE cv_id = { DXGI_FORMAT_R32_UINT, { .Color = { 0.0f, 0.0f, 0.0f, 0.0f } } };
	D3D12_CLEAR_VALUE cv_hdr = { DXGI_FORMAT_R11G11B10_FLOAT, { .Color = { 0.0f, 0.0f, 0.0f, 1.0f } } };
	UINT *rgba = NULL, *raw_hdr = NULL;
	uint32_t sb[4 * 12];
	uint32_t raw_ctr[4] = { 0 }, raw_crn[4] = { 0 };
	char path[MAX_PATH];
	int q, bad = 0, err = 1;

	if (wk_make_rs_from_blob(c, wk_vs_tri_z, sizeof(wk_vs_tri_z), &rs) ||
	    wk_make_cs_pso(c, rs, wk_cs_comp_pass, sizeof(wk_cs_comp_pass), &pso_comp) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, TRUE, &heap) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4, FALSE, &rtv_h) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 2, FALSE, &dsv_h))
		goto out;

	{
		D3D12_GRAPHICS_PIPELINE_STATE_DESC gd;

		memset(&gd, 0, sizeof(gd));
		gd.pRootSignature = rs;
		gd.VS.pShaderBytecode = wk_vs_tri_z; gd.VS.BytecodeLength = sizeof(wk_vs_tri_z);
		gd.PS.pShaderBytecode = wk_ps_id_only; gd.PS.BytecodeLength = sizeof(wk_ps_id_only);
		gd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		gd.SampleMask = UINT_MAX;
		gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		gd.DepthStencilState.DepthEnable = TRUE;
		gd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
		gd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER;
		gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		gd.NumRenderTargets = 1;
		gd.RTVFormats[0] = DXGI_FORMAT_R32_UINT;
		gd.DSVFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
		gd.SampleDesc.Count = 1;
		WK_CHECK("pso_pre_nost", ID3D12Device_CreateGraphicsPipelineState(c->dev, &gd, &IID_ID3D12PipelineState, (void **)&pso_pre_nost));

		gd.DepthStencilState.StencilEnable = TRUE;
		gd.DepthStencilState.StencilReadMask = 0xFF;
		gd.DepthStencilState.StencilWriteMask = 0xFF;
		gd.DepthStencilState.FrontFace.StencilFailOp = D3D12_STENCIL_OP_KEEP;
		gd.DepthStencilState.FrontFace.StencilDepthFailOp = D3D12_STENCIL_OP_KEEP;
		gd.DepthStencilState.FrontFace.StencilPassOp = D3D12_STENCIL_OP_REPLACE;
		gd.DepthStencilState.FrontFace.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
		gd.DepthStencilState.BackFace = gd.DepthStencilState.FrontFace;
		WK_CHECK("pso_pre_st", ID3D12Device_CreateGraphicsPipelineState(c->dev, &gd, &IID_ID3D12PipelineState, (void **)&pso_pre_st));

		gd.PS.pShaderBytecode = wk_ps_color_only; gd.PS.BytecodeLength = sizeof(wk_ps_color_only);
		gd.RTVFormats[0] = DXGI_FORMAT_R11G11B10_FLOAT;
		gd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
		gd.DepthStencilState.StencilEnable = FALSE;
		gd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
		WK_CHECK("pso_tri_ge", ID3D12Device_CreateGraphicsPipelineState(c->dev, &gd, &IID_ID3D12PipelineState, (void **)&pso_tri_ge));
		WK_CHECK("pso_sky", ID3D12Device_CreateGraphicsPipelineState(c->dev, &gd, &IID_ID3D12PipelineState, (void **)&pso_sky));

		gd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_EQUAL;
		WK_CHECK("pso_tri_eq", ID3D12Device_CreateGraphicsPipelineState(c->dev, &gd, &IID_ID3D12PipelineState, (void **)&pso_tri_eq));
	}

	if (wk_tex2d(c, 32, 32, 1, 1, 1, DXGI_FORMAT_R32G8X24_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv_ds, &d32s8) ||
	    wk_tex2d(c, 32, 32, 1, 1, 1, DXGI_FORMAT_R32_UINT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv_id, &rt_id) ||
	    wk_tex2d(c, 32, 32, 1, 1, 1, DXGI_FORMAT_R11G11B10_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv_hdr, &rt_hdr) ||
	    wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &vis) ||
	    wk_buf(c, &wk_def_heap, 256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &sbuf))
		goto out;

	{
		D3D12_DEPTH_STENCIL_VIEW_DESC dsv;
		D3D12_SHADER_RESOURCE_VIEW_DESC sv;
		D3D12_UNORDERED_ACCESS_VIEW_DESC uv;

		ID3D12Device_CreateRenderTargetView(c->dev, rt_id, NULL, wk_cpu(rtv_h, c->inc_rtv, 0));
		ID3D12Device_CreateRenderTargetView(c->dev, rt_hdr, NULL, wk_cpu(rtv_h, c->inc_rtv, 1));

		memset(&dsv, 0, sizeof(dsv));
		dsv.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
		dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
		ID3D12Device_CreateDepthStencilView(c->dev, d32s8, &dsv, wk_cpu(dsv_h, c->inc_dsv, 0));

		memset(&sv, 0, sizeof(sv));
		sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		sv.Texture2D.MipLevels = 1;
		sv.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
		ID3D12Device_CreateShaderResourceView(c->dev, d32s8, &sv, wk_cpu(heap, c->inc_srv, 0));
		sv.Format = DXGI_FORMAT_R11G11B10_FLOAT;
		ID3D12Device_CreateShaderResourceView(c->dev, rt_hdr, &sv, wk_cpu(heap, c->inc_srv, 1));
		sv.Format = DXGI_FORMAT_R32_UINT;
		ID3D12Device_CreateShaderResourceView(c->dev, rt_id, &sv, wk_cpu(heap, c->inc_srv, 2));
		sv.Format = DXGI_FORMAT_R11G11B10_FLOAT;
		ID3D12Device_CreateShaderResourceView(c->dev, rt_hdr, &sv, wk_cpu(heap, c->inc_srv, 3));
		ID3D12Device_CreateShaderResourceView(c->dev, rt_hdr, &sv, wk_cpu(heap, c->inc_srv, 4));
		ID3D12Device_CreateShaderResourceView(c->dev, rt_hdr, &sv, wk_cpu(heap, c->inc_srv, 5));

		memset(&uv, 0, sizeof(uv));
		uv.Format = DXGI_FORMAT_R8G8B8A8_UNORM; uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		ID3D12Device_CreateUnorderedAccessView(c->dev, vis, NULL, &uv, wk_cpu(heap, c->inc_srv, 6));
		memset(&uv, 0, sizeof(uv));
		uv.Format = DXGI_FORMAT_R32_TYPELESS; uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uv.Buffer.NumElements = 64; uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
		ID3D12Device_CreateUnorderedAccessView(c->dev, sbuf, NULL, &uv, wk_cpu(heap, c->inc_srv, 7));
	}

	raw_hdr = (UINT *)malloc(32u * 32u * 4u);
	if (!raw_hdr) goto out;

	for (q = 0; q < 4; q++) {
		ID3D12CommandAllocator *al = NULL;
		ID3D12GraphicsCommandList4 *cl = NULL;
		D3D12_VIEWPORT vp = { 0.0f, 0.0f, 32.0f, 32.0f, 0.0f, 1.0f };
		D3D12_RECT sc = { 0, 0, 32, 32 };
		D3D12_CPU_DESCRIPTOR_HANDLE rtv_id_h = wk_cpu(rtv_h, c->inc_rtv, 0);
		D3D12_CPU_DESCRIPTOR_HANDLE rtv_hdr_h = wk_cpu(rtv_h, c->inc_rtv, 1);
		D3D12_CPU_DESCRIPTOR_HANDLE dsv0_h = wk_cpu(dsv_h, c->inc_dsv, 0);
		float push[8];

		if (wk_alloc_list(c, &al, &cl)) goto out;
		ID3D12GraphicsCommandList4_SetGraphicsRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_RSSetViewports(cl, 1, &vp);
		ID3D12GraphicsCommandList4_RSSetScissorRects(cl, 1, &sc);
		ID3D12GraphicsCommandList4_IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

		/* Pass 1: Prepass (R32_UINT + D32_FLOAT_S8X24_UINT, clear Z=0 S=0, GREATER, depth write ON) */
		if (q < 3) {
			D3D12_RENDER_PASS_RENDER_TARGET_DESC rp_rt;
			D3D12_RENDER_PASS_DEPTH_STENCIL_DESC rp_ds;

			memset(&rp_rt, 0, sizeof(rp_rt));
			rp_rt.cpuDescriptor = rtv_id_h;
			rp_rt.BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR;
			rp_rt.BeginningAccess.Clear.ClearValue = cv_id;
			rp_rt.EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;

			memset(&rp_ds, 0, sizeof(rp_ds));
			rp_ds.cpuDescriptor = dsv0_h;
			rp_ds.DepthBeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR;
			rp_ds.DepthBeginningAccess.Clear.ClearValue = cv_ds;
			rp_ds.DepthEndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
			rp_ds.StencilBeginningAccess = rp_ds.DepthBeginningAccess;
			rp_ds.StencilEndingAccess = rp_ds.DepthEndingAccess;

			ID3D12GraphicsCommandList4_BeginRenderPass(cl, 1, &rp_rt, &rp_ds, D3D12_RENDER_PASS_FLAG_NONE);
		} else {
			const float z0[4] = { 0, 0, 0, 0 };
			ID3D12GraphicsCommandList4_OMSetRenderTargets(cl, 1, &rtv_id_h, FALSE, &dsv0_h);
			ID3D12GraphicsCommandList4_ClearRenderTargetView(cl, rtv_id_h, z0, 0, NULL);
			ID3D12GraphicsCommandList4_ClearDepthStencilView(cl, dsv0_h, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0.0f, 0, 0, NULL);
		}
		ID3D12GraphicsCommandList4_SetPipelineState(cl, q == 2 ? pso_pre_nost : pso_pre_st);
		ID3D12GraphicsCommandList4_OMSetStencilRef(cl, 0xFFu);
		set_quad_push(push, 2.0f, 0.0f, 0.0f, 0.0f, 0.5f, 0x12345678u, 0u, 0u);
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 8, push, 0);
		ID3D12GraphicsCommandList4_DrawInstanced(cl, 3, 1, 0, 0);
		if (q < 3)
			ID3D12GraphicsCommandList4_EndRenderPass(cl);

		/* Pass 2: Same D32S8 preserved + R11G11B10_FLOAT color, redraw tri (no depth write), then fullscreen blue sky z=0 */
		if (q < 3) {
			D3D12_RENDER_PASS_RENDER_TARGET_DESC rp_rt;
			D3D12_RENDER_PASS_DEPTH_STENCIL_DESC rp_ds;

			memset(&rp_rt, 0, sizeof(rp_rt));
			rp_rt.cpuDescriptor = rtv_hdr_h;
			rp_rt.BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR;
			rp_rt.BeginningAccess.Clear.ClearValue = cv_hdr;
			rp_rt.EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;

			memset(&rp_ds, 0, sizeof(rp_ds));
			rp_ds.cpuDescriptor = dsv0_h;
			rp_ds.DepthBeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE;
			rp_ds.DepthEndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
			rp_ds.StencilBeginningAccess = rp_ds.DepthBeginningAccess;
			rp_ds.StencilEndingAccess = rp_ds.DepthEndingAccess;

			ID3D12GraphicsCommandList4_BeginRenderPass(cl, 1, &rp_rt, &rp_ds, D3D12_RENDER_PASS_FLAG_NONE);
		} else {
			const float z0[4] = { 0, 0, 0, 1 };
			ID3D12GraphicsCommandList4_OMSetRenderTargets(cl, 1, &rtv_hdr_h, FALSE, &dsv0_h);
			ID3D12GraphicsCommandList4_ClearRenderTargetView(cl, rtv_hdr_h, z0, 0, NULL);
		}
		ID3D12GraphicsCommandList4_SetPipelineState(cl, q == 0 ? pso_tri_ge : pso_tri_eq);
		/* Green triangle: R=0x33(0.20), G=0xE6(0.90), B=0x4C(0.30) */
		set_quad_push(push, 2.0f, 0.0f, 0.0f, 0.0f, 0.5f, 0u, 0xFF4CE633u, 0u);
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 8, push, 0);
		ID3D12GraphicsCommandList4_DrawInstanced(cl, 3, 1, 0, 0);

		/* Solid blue fullscreen sky at z=0.0, GREATER_EQUAL, no depth writes: R=0x0D(0.05), G=0x33(0.20), B=0xF2(0.95) */
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_sky);
		set_quad_push(push, 2.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0u, 0xFFF2330Du, 1u);
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 8, push, 0);
		ID3D12GraphicsCommandList4_DrawInstanced(cl, 3, 1, 0, 0);
		if (q < 3)
			ID3D12GraphicsCommandList4_EndRenderPass(cl);

		wk_barrier_tr(cl, rt_id, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		wk_barrier_tr(cl, rt_hdr, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		wk_barrier_tr(cl, d32s8, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_comp);
		ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 1, &heap);
		set_quad_push(push, 0, 0, 0, 0, 0, (UINT)q, 0, 2u);
		ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 0, 8, push, 0);
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 1, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_Dispatch(cl, 4, 4, 1);
		wk_barrier_uav(cl, vis);
		wk_barrier_uav(cl, sbuf);

		if (wk_run_list(c, cl, qname[q])) {
			WK_RELEASE(cl); WK_RELEASE(al);
			goto out;
		}
		WK_RELEASE(cl); WK_RELEASE(al);

		if (wk_readback_tex2d_rgba8(c, rt_hdr, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, 32, 32, raw_hdr))
			goto out;
		raw_ctr[q] = raw_hdr[16 * 32 + 16];
		raw_crn[q] = raw_hdr[2 * 32 + 2];

		if (q < 3) {
			if (wk_alloc_list(c, &al, &cl)) goto out;
			wk_barrier_tr(cl, rt_id, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
			wk_barrier_tr(cl, rt_hdr, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
			wk_barrier_tr(cl, d32s8, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE);
			if (wk_run_list(c, cl, "d32s8_reset")) {
				WK_RELEASE(cl); WK_RELEASE(al);
				goto out;
			}
			WK_RELEASE(cl); WK_RELEASE(al);
		}
	}

	if (wk_readback_buf(c, sbuf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, sizeof(sb), sb)) goto out;
	rgba = (UINT *)malloc(64u * 64u * 4u);
	if (!rgba || wk_readback_tex2d_rgba8(c, vis, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 64, 64, rgba))
		goto out;
	wk_out_path(c, "d32s8_passes", "ppm", path, sizeof(path));
	wk_write_ppm(path, 64, 64, rgba);

	for (q = 0; q < 4; q++) {
		const uint32_t *p = &sb[q * 12];
		float cr, cg, cb, cz, br, bg, bb, bz;
		uint32_t cid = p[4], bid = p[10];
		int ok;

		memcpy(&cr, &p[0], 4); memcpy(&cg, &p[1], 4); memcpy(&cb, &p[2], 4); memcpy(&cz, &p[3], 4);
		memcpy(&br, &p[6], 4); memcpy(&bg, &p[7], 4); memcpy(&bb, &p[8], 4); memcpy(&bz, &p[9], 4);
		ok = (cid == 0x12345678u && bid == 0u &&
		      fabsf(cz - 0.5f) < 0.01f && fabsf(bz - 0.0f) < 0.01f &&
		      fabsf(cr - 0.20f) < 0.05f && fabsf(cg - 0.90f) < 0.05f && fabsf(cb - 0.30f) < 0.05f &&
		      fabsf(br - 0.05f) < 0.05f && fabsf(bg - 0.20f) < 0.05f && fabsf(bb - 0.95f) < 0.05f);
		printf("  %s [%s]: ctr=(%.3f,%.3f,%.3f) raw=0x%08x z=%.3f id=0x%08x | sky=(%.3f,%.3f,%.3f) raw=0x%08x z=%.3f id=0x%08x\n",
		       qname[q], ok ? "OK" : "DIFF",
		       cr, cg, cb, raw_ctr[q], cz, cid,
		       br, bg, bb, raw_crn[q], bz, bid);
		if (!ok)
			bad++;
	}
	if (bad)
		goto out;
	err = 0;
out:
	free(raw_hdr);
	free(rgba);
	WK_RELEASE(sbuf); WK_RELEASE(vis);
	WK_RELEASE(rt_hdr); WK_RELEASE(rt_id); WK_RELEASE(d32s8);
	WK_RELEASE(dsv_h); WK_RELEASE(rtv_h); WK_RELEASE(heap);
	WK_RELEASE(pso_comp); WK_RELEASE(pso_sky); WK_RELEASE(pso_tri_eq); WK_RELEASE(pso_tri_ge);
	WK_RELEASE(pso_pre_nost); WK_RELEASE(pso_pre_st); WK_RELEASE(rs);
	return err;
}
