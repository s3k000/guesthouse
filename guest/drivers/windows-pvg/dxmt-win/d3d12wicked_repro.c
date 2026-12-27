// SPDX-License-Identifier: MIT
// Surgical repro cases for WickedEngine v0.72.156 DX12 faults:
//   bindless_cmp_mix   - SampleLevel + SampleCmpLevelZero in same bindless half4 range (red sky/clouds)
//   pull_copyq_256m    - 256 MiB Buffer<T> + 16-bit index + Copy queue + full 58-range RS + SV_ClipDistance0
//   depth_copy_typeless- CopyResource(R32_TYPELESS NONE, R32_TYPELESS ALLOW_DEPTH_STENCIL)
//   depth_msaa_resolve - ResolveSubresourceRegion(1x R32_TYPELESS NONE, 4x D32_FLOAT)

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

static float unpack_r11g11b10_ch(uint32_t bits, int mbits)
{
	uint32_t exp = (bits >> mbits) & 0x1Fu;
	uint32_t man = bits & ((1u << mbits) - 1u);

	if (exp == 0)
		return ldexpf((float)man, -14 - mbits);
	if (exp == 31)
		return 0.0f;
	return ldexpf((float)((1u << mbits) | man), (int)exp - 15 - mbits);
}

static void unpack_r11g11b10(uint32_t w, float rgb[3])
{
	rgb[0] = unpack_r11g11b10_ch(w & 0x7FFu, 6);
	rgb[1] = unpack_r11g11b10_ch((w >> 11) & 0x7FFu, 6);
	rgb[2] = unpack_r11g11b10_ch((w >> 22) & 0x3FFu, 5);
}

static float f16_to_f32(uint16_t h)
{
	uint32_t sign = ((uint32_t)h & 0x8000u) << 16;
	uint32_t exp = (h >> 10) & 0x1Fu;
	uint32_t man = h & 0x3FFu;
	uint32_t out;
	float f;

	if (exp == 0) {
		if (man == 0)
			out = sign;
		else
			return (sign ? -1.0f : 1.0f) * ldexpf((float)man, -24);
	} else if (exp == 31) {
		out = sign | 0x7F800000u | (man << 13);
	} else {
		out = sign | ((exp + 112u) << 23) | (man << 13);
	}
	memcpy(&f, &out, 4);
	return f;
}

int wk_case_bindless_cmp_mix(struct wk_ctx *c)
{
	ID3D12RootSignature *rs60 = NULL, *rs66 = NULL;
	ID3D12PipelineState *pso_ctrl = NULL, *pso_mix60 = NULL, *pso_mix66 = NULL, *pso_cs = NULL;
	ID3D12DescriptorHeap *heap = NULL, *smp_h = NULL, *rtv_h = NULL;
	ID3D12Resource *sky_tex = NULL, *sh_tex = NULL;
	ID3D12Resource *rt_ctrl = NULL, *rt_mix60 = NULL, *rt_mix66 = NULL, *cs_out = NULL;
	ID3D12Resource *cb0 = NULL, *cb1 = NULL, *cb2 = NULL;
	ID3D12CommandAllocator *al = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	D3D12_CLEAR_VALUE cv_hdr = { DXGI_FORMAT_R11G11B10_FLOAT, { .Color = { 0, 0, 0, 1 } } };
	struct rp_frame_cb fcb;
	struct rp_cam_cb ccb;
	struct rp_extra_cb ecb;
	uint16_t *sky_init = NULL;
	float *sh_init = NULL;
	UINT *raw32 = NULL, *ppm = NULL;
	uint16_t *cs_raw = NULL;
	char path[MAX_PATH];
	int x, y, fails = 0, err = 1;
	float exp_rgb[3] = { 0.3174f, 0.4873f, 0.7070f };
	float got_ctrl[3], got_m60[3], got_m66[3] = { 0 }, got_cs[4];
	uint32_t w_ctrl = 0, w_m60 = 0, w_m66 = 0;

	if (wk_make_rs_from_blob(c, wk_ps_h4_ctrl, sizeof(wk_ps_h4_ctrl), &rs60) ||
	    make_gfx_pso(c, rs60, wk_vs_fs_tri, sizeof(wk_vs_fs_tri),
			 wk_ps_h4_ctrl, sizeof(wk_ps_h4_ctrl),
			 DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_UNKNOWN, &pso_ctrl) ||
	    make_gfx_pso(c, rs60, wk_vs_fs_tri, sizeof(wk_vs_fs_tri),
			 wk_ps_h4_cmp_mix_60, sizeof(wk_ps_h4_cmp_mix_60),
			 DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_UNKNOWN, &pso_mix60) ||
	    wk_make_cs_pso(c, rs60, wk_cs_h4_cmp_mix_60, sizeof(wk_cs_h4_cmp_mix_60), &pso_cs) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64, TRUE, &heap) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 16, TRUE, &smp_h) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4, FALSE, &rtv_h))
		goto out;

	if (c->max_sm >= D3D_SHADER_MODEL_6_6) {
		if (wk_make_rs_from_blob(c, wk_ps_h4_cmp_mix_66, sizeof(wk_ps_h4_cmp_mix_66), &rs66) ||
		    make_gfx_pso(c, rs66, wk_vs_fs_tri_66, sizeof(wk_vs_fs_tri_66),
				 wk_ps_h4_cmp_mix_66, sizeof(wk_ps_h4_cmp_mix_66),
				 DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_UNKNOWN, &pso_mix66))
			goto out;
	}

	memset(&fcb, 0, sizeof(fcb));
	fcb.f_sky_tex = 48u;
	fcb.f_shadow_tex = 49u;
	memset(&ccb, 0, sizeof(ccb));
	memset(&ecb, 0, sizeof(ecb));
	ecb.tint[0] = ecb.tint[1] = ecb.tint[2] = ecb.tint[3] = 1.0f;

	if (wk_upload_buf(c, &fcb, sizeof(fcb), &cb0) ||
	    wk_upload_buf(c, &ccb, sizeof(ccb), &cb1) ||
	    wk_upload_buf(c, &ecb, sizeof(ecb), &cb2) ||
	    wk_tex2d(c, 32, 32, 1, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT,
		     D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &sky_tex) ||
	    wk_tex2d(c, 32, 32, 1, 1, 1, DXGI_FORMAT_R32_FLOAT,
		     D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &sh_tex) ||
	    wk_tex2d(c, 32, 32, 1, 1, 1, DXGI_FORMAT_R11G11B10_FLOAT,
		     D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv_hdr, &rt_ctrl) ||
	    wk_tex2d(c, 32, 32, 1, 1, 1, DXGI_FORMAT_R11G11B10_FLOAT,
		     D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv_hdr, &rt_mix60) ||
	    wk_tex2d(c, 32, 32, 1, 1, 1, DXGI_FORMAT_R11G11B10_FLOAT,
		     D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv_hdr, &rt_mix66) ||
	    wk_tex2d(c, 32, 32, 1, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT,
		     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &cs_out))
		goto out;

	sky_init = (uint16_t *)malloc(32u * 32u * 8u);
	sh_init = (float *)malloc(32u * 32u * 4u);
	if (!sky_init || !sh_init) goto out;
	for (y = 0; y < 32; y++) {
		for (x = 0; x < 32; x++) {
			uint16_t *p = &sky_init[(y * 32 + x) * 4];
			p[0] = wk_f32_to_f16(exp_rgb[0]);
			p[1] = wk_f32_to_f16(exp_rgb[1]);
			p[2] = wk_f32_to_f16(exp_rgb[2]);
			p[3] = wk_f32_to_f16(1.0f);
			sh_init[y * 32 + x] = 0.8f;
		}
	}
	if (wk_upload_tex2d(c, sky_tex, D3D12_RESOURCE_STATE_COPY_DEST, 32, 32, 8, sky_init) ||
	    wk_upload_tex2d(c, sh_tex, D3D12_RESOURCE_STATE_COPY_DEST, 32, 32, 4, sh_init))
		goto out;

	{
		D3D12_SHADER_RESOURCE_VIEW_DESC sv;
		D3D12_UNORDERED_ACCESS_VIEW_DESC uv;
		D3D12_SAMPLER_DESC sd;

		ID3D12Device_CreateRenderTargetView(c->dev, rt_ctrl, NULL, wk_cpu(rtv_h, c->inc_rtv, 0));
		ID3D12Device_CreateRenderTargetView(c->dev, rt_mix60, NULL, wk_cpu(rtv_h, c->inc_rtv, 1));
		ID3D12Device_CreateRenderTargetView(c->dev, rt_mix66, NULL, wk_cpu(rtv_h, c->inc_rtv, 2));

		/* Direct table at heap[0..42]: 11 CBV + 16 SRV + 16 UAV (u0 = slot 27) */
		memset(&uv, 0, sizeof(uv));
		uv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		ID3D12Device_CreateUnorderedAccessView(c->dev, cs_out, NULL, &uv, wk_cpu(heap, c->inc_srv, 27));

		/* Bindless slots 48 & 49 */
		memset(&sv, 0, sizeof(sv));
		sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		sv.Texture2D.MipLevels = 1;
		sv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		ID3D12Device_CreateShaderResourceView(c->dev, sky_tex, &sv, wk_cpu(heap, c->inc_srv, 48));
		sv.Format = DXGI_FORMAT_R32_FLOAT;
		ID3D12Device_CreateShaderResourceView(c->dev, sh_tex, &sv, wk_cpu(heap, c->inc_srv, 49));

		memset(&sd, 0, sizeof(sd));
		sd.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
		sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
		ID3D12Device_CreateSampler(c->dev, &sd, wk_cpu(smp_h, c->inc_smp, 0));
	}

	if (wk_alloc_list(c, &al, &cl)) goto out;
	{
		ID3D12DescriptorHeap *heaps[2] = { heap, smp_h };
		D3D12_VIEWPORT vp = { 0, 0, 32, 32, 0, 1 };
		D3D12_RECT sc = { 0, 0, 32, 32 };
		UINT push[12] = { 0 }; /* p2 = 0 -> SampleCmpLevelZero branch NOT taken! */
		D3D12_CPU_DESCRIPTOR_HANDLE r0 = wk_cpu(rtv_h, c->inc_rtv, 0);
		D3D12_CPU_DESCRIPTOR_HANDLE r1 = wk_cpu(rtv_h, c->inc_rtv, 1);
		D3D12_CPU_DESCRIPTOR_HANDLE r2 = wk_cpu(rtv_h, c->inc_rtv, 2);
		D3D12_GPU_VIRTUAL_ADDRESS g0 = ID3D12Resource_GetGPUVirtualAddress(cb0);
		D3D12_GPU_VIRTUAL_ADDRESS g1 = ID3D12Resource_GetGPUVirtualAddress(cb1);
		D3D12_GPU_VIRTUAL_ADDRESS g2 = ID3D12Resource_GetGPUVirtualAddress(cb2);

		wk_barrier_tr(cl, sky_tex, D3D12_RESOURCE_STATE_COPY_DEST,
			      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		wk_barrier_tr(cl, sh_tex, D3D12_RESOURCE_STATE_COPY_DEST,
			      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

		ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 2, heaps);
		ID3D12GraphicsCommandList4_RSSetViewports(cl, 1, &vp);
		ID3D12GraphicsCommandList4_RSSetScissorRects(cl, 1, &sc);
		ID3D12GraphicsCommandList4_IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

		/* SM 6.0 control & cmp_mix PS */
		ID3D12GraphicsCommandList4_SetGraphicsRootSignature(cl, rs60);
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 12, push, 0);
		ID3D12GraphicsCommandList4_SetGraphicsRootConstantBufferView(cl, 1, g0);
		ID3D12GraphicsCommandList4_SetGraphicsRootConstantBufferView(cl, 2, g1);
		ID3D12GraphicsCommandList4_SetGraphicsRootConstantBufferView(cl, 3, g2);
		ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 4, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 5, wk_gpu(smp_h, c->inc_smp, 0));
		ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 6, wk_gpu(smp_h, c->inc_smp, 0));
		ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 7, wk_gpu(heap, c->inc_srv, 0));

		ID3D12GraphicsCommandList4_ClearRenderTargetView(cl, r0, cv_hdr.Color, 0, NULL);
		ID3D12GraphicsCommandList4_OMSetRenderTargets(cl, 1, &r0, FALSE, NULL);
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_ctrl);
		ID3D12GraphicsCommandList4_DrawInstanced(cl, 3, 1, 0, 0);

		ID3D12GraphicsCommandList4_ClearRenderTargetView(cl, r1, cv_hdr.Color, 0, NULL);
		ID3D12GraphicsCommandList4_OMSetRenderTargets(cl, 1, &r1, FALSE, NULL);
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_mix60);
		ID3D12GraphicsCommandList4_DrawInstanced(cl, 3, 1, 0, 0);

		/* SM 6.6 ResourceDescriptorHeap cmp_mix PS */
		if (pso_mix66) {
			ID3D12GraphicsCommandList4_SetGraphicsRootSignature(cl, rs66);
			ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 12, push, 0);
			ID3D12GraphicsCommandList4_SetGraphicsRootConstantBufferView(cl, 1, g0);
			ID3D12GraphicsCommandList4_SetGraphicsRootConstantBufferView(cl, 2, g1);
			ID3D12GraphicsCommandList4_SetGraphicsRootConstantBufferView(cl, 3, g2);
			ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 4, wk_gpu(heap, c->inc_srv, 0));
			ID3D12GraphicsCommandList4_ClearRenderTargetView(cl, r2, cv_hdr.Color, 0, NULL);
			ID3D12GraphicsCommandList4_OMSetRenderTargets(cl, 1, &r2, FALSE, NULL);
			ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_mix66);
			ID3D12GraphicsCommandList4_DrawInstanced(cl, 3, 1, 0, 0);
		}

		/* SM 6.0 cmp_mix CS (clouds pattern) */
		ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs60);
		ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 0, 12, push, 0);
		ID3D12GraphicsCommandList4_SetComputeRootConstantBufferView(cl, 1, g0);
		ID3D12GraphicsCommandList4_SetComputeRootConstantBufferView(cl, 2, g1);
		ID3D12GraphicsCommandList4_SetComputeRootConstantBufferView(cl, 3, g2);
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 4, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 5, wk_gpu(smp_h, c->inc_smp, 0));
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 6, wk_gpu(smp_h, c->inc_smp, 0));
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 7, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_cs);
		ID3D12GraphicsCommandList4_Dispatch(cl, 4, 4, 1);
		wk_barrier_uav(cl, cs_out);
	}
	if (wk_run_list(c, cl, "bindless_cmp_mix")) goto out;

	raw32 = (UINT *)malloc(32u * 32u * 4u);
	ppm = (UINT *)calloc(64u * 64u, 4u);
	cs_raw = (uint16_t *)malloc(32u * 32u * 8u);
	if (!raw32 || !ppm || !cs_raw) goto out;

	if (wk_readback_tex2d_rgba8(c, rt_ctrl, D3D12_RESOURCE_STATE_RENDER_TARGET, 32, 32, raw32)) goto out;
	w_ctrl = raw32[16 * 32 + 16];
	unpack_r11g11b10(w_ctrl, got_ctrl);
	for (y = 0; y < 32; y++)
		for (x = 0; x < 32; x++) {
			float rgb[3];
			unpack_r11g11b10(raw32[y * 32 + x], rgb);
			ppm[y * 64 + x] = 0xFF000000u |
				((UINT)(fminf(fmaxf(rgb[0], 0.0f), 1.0f) * 255.0f)) |
				((UINT)(fminf(fmaxf(rgb[1], 0.0f), 1.0f) * 255.0f) << 8) |
				((UINT)(fminf(fmaxf(rgb[2], 0.0f), 1.0f) * 255.0f) << 16);
		}

	if (wk_readback_tex2d_rgba8(c, rt_mix60, D3D12_RESOURCE_STATE_RENDER_TARGET, 32, 32, raw32)) goto out;
	w_m60 = raw32[16 * 32 + 16];
	unpack_r11g11b10(w_m60, got_m60);
	for (y = 0; y < 32; y++)
		for (x = 0; x < 32; x++) {
			float rgb[3];
			unpack_r11g11b10(raw32[y * 32 + x], rgb);
			ppm[y * 64 + (32 + x)] = 0xFF000000u |
				((UINT)(fminf(fmaxf(rgb[0], 0.0f), 1.0f) * 255.0f)) |
				((UINT)(fminf(fmaxf(rgb[1], 0.0f), 1.0f) * 255.0f) << 8) |
				((UINT)(fminf(fmaxf(rgb[2], 0.0f), 1.0f) * 255.0f) << 16);
		}

	if (pso_mix66) {
		if (wk_readback_tex2d_rgba8(c, rt_mix66, D3D12_RESOURCE_STATE_RENDER_TARGET, 32, 32, raw32)) goto out;
		w_m66 = raw32[16 * 32 + 16];
		unpack_r11g11b10(w_m66, got_m66);
		for (y = 0; y < 32; y++)
			for (x = 0; x < 32; x++) {
				float rgb[3];
				unpack_r11g11b10(raw32[y * 32 + x], rgb);
				ppm[(32 + y) * 64 + x] = 0xFF000000u |
					((UINT)(fminf(fmaxf(rgb[0], 0.0f), 1.0f) * 255.0f)) |
					((UINT)(fminf(fmaxf(rgb[1], 0.0f), 1.0f) * 255.0f) << 8) |
					((UINT)(fminf(fmaxf(rgb[2], 0.0f), 1.0f) * 255.0f) << 16);
			}
	}

	/* Read back 32x32 RGBA16F CS output via CopyTextureRegion */
	{
		ID3D12CommandAllocator *al2 = NULL;
		ID3D12GraphicsCommandList4 *cl2 = NULL;
		ID3D12Resource *rb = NULL;
		UINT pitch = (UINT)WK_ALIGN(32u * 8u, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
		D3D12_TEXTURE_COPY_LOCATION src_loc, dst_loc;
		void *mapped = NULL;
		D3D12_RANGE rr = { 0, (SIZE_T)pitch * 32u };
		D3D12_RANGE wr = { 0, 0 };

		if (wk_buf(c, &wk_rb_heap, (UINT64)pitch * 32u, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &rb) ||
		    wk_alloc_list(c, &al2, &cl2)) { WK_RELEASE(rb); goto out; }
		wk_barrier_tr(cl2, cs_out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
		memset(&src_loc, 0, sizeof(src_loc));
		src_loc.pResource = cs_out;
		src_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		memset(&dst_loc, 0, sizeof(dst_loc));
		dst_loc.pResource = rb;
		dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		dst_loc.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		dst_loc.PlacedFootprint.Footprint.Width = 32;
		dst_loc.PlacedFootprint.Footprint.Height = 32;
		dst_loc.PlacedFootprint.Footprint.Depth = 1;
		dst_loc.PlacedFootprint.Footprint.RowPitch = pitch;
		ID3D12GraphicsCommandList4_CopyTextureRegion(cl2, &dst_loc, 0, 0, 0, &src_loc, NULL);
		if (wk_run_list(c, cl2, "rb_cs_h4")) { WK_RELEASE(cl2); WK_RELEASE(al2); WK_RELEASE(rb); goto out; }
		WK_RELEASE(cl2); WK_RELEASE(al2);
		if (SUCCEEDED(ID3D12Resource_Map(rb, 0, &rr, &mapped))) {
			for (y = 0; y < 32; y++)
				memcpy(cs_raw + y * 32 * 4, (const uint8_t *)mapped + y * pitch, 32u * 8u);
			ID3D12Resource_Unmap(rb, 0, &wr);
		}
		WK_RELEASE(rb);
		got_cs[0] = f16_to_f32(cs_raw[(16 * 32 + 16) * 4 + 0]);
		got_cs[1] = f16_to_f32(cs_raw[(16 * 32 + 16) * 4 + 1]);
		got_cs[2] = f16_to_f32(cs_raw[(16 * 32 + 16) * 4 + 2]);
		got_cs[3] = f16_to_f32(cs_raw[(16 * 32 + 16) * 4 + 3]);
		for (y = 0; y < 32; y++)
			for (x = 0; x < 32; x++) {
				const uint16_t *p = &cs_raw[(y * 32 + x) * 4];
				float r = f16_to_f32(p[0]), g = f16_to_f32(p[1]), b = f16_to_f32(p[2]);
				ppm[(32 + y) * 64 + (32 + x)] = 0xFF000000u |
					((UINT)(fminf(fmaxf(r, 0.0f), 1.0f) * 255.0f)) |
					((UINT)(fminf(fmaxf(g, 0.0f), 1.0f) * 255.0f) << 8) |
					((UINT)(fminf(fmaxf(b, 0.0f), 1.0f) * 255.0f) << 16);
			}
	}

	wk_out_path(c, "bindless_cmp_mix", "ppm", path, sizeof(path));
	wk_write_ppm(path, 64, 64, ppm);

	{
		bool ok_c = fabsf(got_ctrl[0] - exp_rgb[0]) < 0.03f && fabsf(got_ctrl[1] - exp_rgb[1]) < 0.03f && fabsf(got_ctrl[2] - exp_rgb[2]) < 0.03f;
		bool ok_60 = fabsf(got_m60[0] - exp_rgb[0]) < 0.03f && fabsf(got_m60[1] - exp_rgb[1]) < 0.03f && fabsf(got_m60[2] - exp_rgb[2]) < 0.03f;
		bool ok_66 = !pso_mix66 || (fabsf(got_m66[0] - exp_rgb[0]) < 0.03f && fabsf(got_m66[1] - exp_rgb[1]) < 0.03f && fabsf(got_m66[2] - exp_rgb[2]) < 0.03f);
		bool ok_cs = fabsf(got_cs[0] - exp_rgb[0]) < 0.03f && fabsf(got_cs[1] - exp_rgb[1]) < 0.03f && fabsf(got_cs[2] - exp_rgb[2]) < 0.03f && fabsf(got_cs[3] - 0.5f) < 0.02f;

		printf("  ps_ctrl(no cmp)  [%s]: rgb=(%.4f,%.4f,%.4f) raw=0x%08x\n", ok_c ? "OK" : "DIFF", got_ctrl[0], got_ctrl[1], got_ctrl[2], w_ctrl);
		printf("  ps_cmp_mix_60    [%s]: rgb=(%.4f,%.4f,%.4f) raw=0x%08x\n", ok_60 ? "OK" : "DIFF", got_m60[0], got_m60[1], got_m60[2], w_m60);
		if (pso_mix66)
			printf("  ps_cmp_mix_66    [%s]: rgb=(%.4f,%.4f,%.4f) raw=0x%08x\n", ok_66 ? "OK" : "DIFF", got_m66[0], got_m66[1], got_m66[2], w_m66);
		printf("  cs_cmp_mix_60    [%s]: rgba=(%.4f,%.4f,%.4f,%.4f)\n", ok_cs ? "OK" : "DIFF", got_cs[0], got_cs[1], got_cs[2], got_cs[3]);
		if (!ok_c || !ok_60 || !ok_66 || !ok_cs)
			fails++;
	}
	if (fails) goto out;
	err = 0;
out:
	free(cs_raw); free(ppm); free(raw32); free(sh_init); free(sky_init);
	WK_RELEASE(cl); WK_RELEASE(al);
	WK_RELEASE(cb2); WK_RELEASE(cb1); WK_RELEASE(cb0);
	WK_RELEASE(cs_out); WK_RELEASE(rt_mix66); WK_RELEASE(rt_mix60); WK_RELEASE(rt_ctrl);
	WK_RELEASE(sh_tex); WK_RELEASE(sky_tex);
	WK_RELEASE(rtv_h); WK_RELEASE(smp_h); WK_RELEASE(heap);
	WK_RELEASE(pso_cs); WK_RELEASE(pso_mix66); WK_RELEASE(pso_mix60); WK_RELEASE(pso_ctrl);
	WK_RELEASE(rs66); WK_RELEASE(rs60);
	return err;
}

/* Fill a 32 KiB geometry block with:
 *   +0:     raw magic 0x13579BDF
 *   +4096:  ib_reorder (4 uints: 0, 1, 2, 3)
 *   +8192:  vb_f4 (4 float4 vertices for quadrant [x0..x1, y0..y1], z=0.5)
 *   +12288: vb_unorm (4 R16G16B16A16_UNORM vertices mapped from [-1,1] -> [0,65535])
 *   +16384: 16-bit index buffer: 6 padding zeros + { 0, 1, 2, 2, 1, 3 } (StartIndexLocation=6)
 *   +20480: 32-bit index buffer: { 0, 1, 2, 2, 1, 3 }
 */
static void fill_geom_block(uint8_t *blk, float x0, float y0, float x1, float y1)
{
	uint32_t magic = 0x13579BDFu;
	uint32_t reord[4] = { 0u, 1u, 2u, 3u };
	float vf4[16] = {
		x0, y0, 0.5f, 1.0f,
		x1, y0, 0.5f, 1.0f,
		x0, y1, 0.5f, 1.0f,
		x1, y1, 0.5f, 1.0f,
	};
	uint16_t vun[16];
	uint16_t idx16[12] = { 0, 0, 0, 0, 0, 0, 0, 1, 2, 2, 1, 3 };
	uint32_t idx32[6] = { 0, 1, 2, 2, 1, 3 };
	int i;

	memset(blk, 0, 32768);
	memcpy(blk + 0, &magic, 4);
	memcpy(blk + 4096, reord, sizeof(reord));
	memcpy(blk + 8192, vf4, sizeof(vf4));
	for (i = 0; i < 4; i++) {
		vun[i * 4 + 0] = (uint16_t)lroundf((vf4[i * 4 + 0] * 0.5f + 0.5f) * 65535.0f);
		vun[i * 4 + 1] = (uint16_t)lroundf((vf4[i * 4 + 1] * 0.5f + 0.5f) * 65535.0f);
		vun[i * 4 + 2] = (uint16_t)lroundf((vf4[i * 4 + 2] * 0.5f + 0.5f) * 65535.0f);
		vun[i * 4 + 3] = 65535u;
	}
	memcpy(blk + 12288, vun, sizeof(vun));
	memcpy(blk + 16384, idx16, sizeof(idx16));
	memcpy(blk + 20480, idx32, sizeof(idx32));
}

int wk_case_pull_copyq_256m(struct wk_ctx *c)
{
	const UINT64 SZ64 = 64ull * 1024ull * 1024ull;
	const UINT64 SZ256 = 256ull * 1024ull * 1024ull;
	const UINT64 OFF64 = 36ull * 1024ull * 1024ull;
	const UINT64 OFF256_A = 140ull * 1024ull * 1024ull;
	const UINT64 OFF256_B = 180ull * 1024ull * 1024ull;
	const UINT64 OFF256_C = 220ull * 1024ull * 1024ull;

	ID3D12CommandQueue *copy_q = NULL;
	ID3D12CommandAllocator *copy_al = NULL, *al = NULL;
	ID3D12GraphicsCommandList *copy_cl = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	ID3D12Fence *copy_fence = NULL;
	HANDLE copy_ev = NULL;

	ID3D12RootSignature *rs = NULL;
	ID3D12PipelineState *pso_col = NULL, *pso_id = NULL, *pso_probe = NULL;
	ID3D12DescriptorHeap *heap = NULL, *smp_h = NULL, *rtv_h = NULL, *dsv_h = NULL;
	ID3D12Resource *buf64 = NULL, *buf256_copy = NULL, *buf256_dir = NULL;
	ID3D12Resource *up_q0 = NULL, *up_q1 = NULL, *up_q2 = NULL, *up_q3 = NULL;
	ID3D12Resource *geom_buf = NULL, *inst_buf = NULL;
	ID3D12Resource *cb0 = NULL, *cb1 = NULL, *cb2 = NULL;
	ID3D12Resource *rt_col = NULL, *rt_id = NULL, *d32s8 = NULL, *rb_probe = NULL;
	D3D12_CLEAR_VALUE cv_c = { DXGI_FORMAT_R8G8B8A8_UNORM, { .Color = { 0.05f, 0.05f, 0.05f, 1.0f } } };
	D3D12_CLEAR_VALUE cv_id = { DXGI_FORMAT_R32_UINT, { .Color = { 0, 0, 0, 0 } } };
	D3D12_CLEAR_VALUE cv_ds = { DXGI_FORMAT_D32_FLOAT_S8X24_UINT, { .DepthStencil = { 0.0f, 0 } } };

	uint8_t *blk = NULL;
	UINT *rgba = NULL, *ids = NULL;
	uint32_t probe[3 * 12];
	struct rp_frame_cb fcb;
	struct rp_cam_cb ccb;
	struct rp_extra_cb ecb;
	struct rp_geom geoms[4];
	struct rp_inst insts[4];
	char path[MAX_PATH];
	int i, fails = 0, err = 1;

	/* Create dedicated COPY queue + allocator + list + fence */
	{
		D3D12_COMMAND_QUEUE_DESC qd;
		memset(&qd, 0, sizeof(qd));
		qd.Type = D3D12_COMMAND_LIST_TYPE_COPY;
		WK_CHECK("CreateCommandQueue(COPY)",
			 ID3D12Device_CreateCommandQueue(c->dev, &qd, &IID_ID3D12CommandQueue, (void **)&copy_q));
		WK_CHECK("CreateCommandAllocator(COPY)",
			 ID3D12Device_CreateCommandAllocator(c->dev, D3D12_COMMAND_LIST_TYPE_COPY,
							     &IID_ID3D12CommandAllocator, (void **)&copy_al));
		WK_CHECK("CreateCommandList(COPY)",
			 ID3D12Device_CreateCommandList(c->dev, 0, D3D12_COMMAND_LIST_TYPE_COPY, copy_al, NULL,
							&IID_ID3D12GraphicsCommandList, (void **)&copy_cl));
		WK_CHECK("CreateFence(COPY)",
			 ID3D12Device_CreateFence(c->dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&copy_fence));
		copy_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
		if (!copy_ev) goto out;
	}

	if (wk_make_rs_from_blob(c, wk_vs_pull_256m, sizeof(wk_vs_pull_256m), &rs) ||
	    make_gfx_pso(c, rs, wk_vs_pull_256m, sizeof(wk_vs_pull_256m),
			 wk_ps_pull_256m, sizeof(wk_ps_pull_256m),
			 DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, &pso_col) ||
	    make_gfx_pso(c, rs, wk_vs_pull_256m, sizeof(wk_vs_pull_256m),
			 wk_ps_pull_256m_id, sizeof(wk_ps_pull_256m_id),
			 DXGI_FORMAT_R32_UINT, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, &pso_id) ||
	    wk_make_cs_pso(c, rs, wk_cs_probe_256m, sizeof(wk_cs_probe_256m), &pso_probe) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 128, TRUE, &heap) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 16, TRUE, &smp_h) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4, FALSE, &rtv_h) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 2, FALSE, &dsv_h))
		goto out;

	/* Buffers: 64 MiB control + TWO 256 MiB suballocated buffers (Copy queue vs Direct queue) */
	if (wk_buf(c, &wk_def_heap, SZ64, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON, &buf64) ||
	    wk_buf(c, &wk_def_heap, SZ256, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON, &buf256_copy) ||
	    wk_buf(c, &wk_def_heap, SZ256, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON, &buf256_dir) ||
	    wk_buf(c, &wk_def_heap, 256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &rb_probe) ||
	    wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv_c, &rt_col) ||
	    wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R32_UINT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv_id, &rt_id) ||
	    wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R32G8X24_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv_ds, &d32s8))
		goto out;

	blk = (uint8_t *)malloc(32768);
	if (!blk) goto out;
	/* Q0 top-left [-0.95,-0.05]x[0.05,0.95], Q1 top-right [0.05,0.95]x[0.05,0.95],
	 * Q2 bot-left [-0.95,-0.05]x[-0.95,-0.05], Q3 bot-right [0.05,0.95]x[-0.95,-0.05] */
	fill_geom_block(blk, -0.95f,  0.05f, -0.05f,  0.95f);
	if (wk_upload_buf(c, blk, 32768, &up_q0)) goto out;
	fill_geom_block(blk,  0.05f,  0.05f,  0.95f,  0.95f);
	if (wk_upload_buf(c, blk, 32768, &up_q1)) goto out;
	fill_geom_block(blk, -0.95f, -0.95f, -0.05f, -0.05f);
	if (wk_upload_buf(c, blk, 32768, &up_q2)) goto out;
	fill_geom_block(blk,  0.05f, -0.95f,  0.95f, -0.05f);
	if (wk_upload_buf(c, blk, 32768, &up_q3)) goto out;

	/* Upload buf256_copy on COPY QUEUE (Q1 at 140 MiB, Q2 at 180 MiB) and signal copy_fence=1 */
	ID3D12GraphicsCommandList_CopyBufferRegion(copy_cl, buf256_copy, OFF256_A, up_q1, 0, 32768);
	ID3D12GraphicsCommandList_CopyBufferRegion(copy_cl, buf256_copy, OFF256_B, up_q2, 0, 32768);
	WK_CHECK("Close(copy_cl)", ID3D12GraphicsCommandList_Close(copy_cl));
	{
		ID3D12CommandList *lists[1] = { (ID3D12CommandList *)copy_cl };
		ID3D12CommandQueue_ExecuteCommandLists(copy_q, 1, lists);
		WK_CHECK("Signal(copy_q)", ID3D12CommandQueue_Signal(copy_q, copy_fence, 1));
		/* Direct queue waits on copy queue fence (exact WickedEngine async upload sync!) */
		WK_CHECK("Wait(direct_q on copy_fence)", ID3D12CommandQueue_Wait(c->queue, copy_fence, 1));
	}

	/* Heap slots:
	 *   27: u0 (unused), 28: u1 = rb_probe
	 *   48: inst_buf, 49: geom_buf
	 *   50..53: buf64@36M    (raw, u32, f4, unorm)
	 *   54..57: buf256_copy@140M (raw, u32, f4, unorm)  -> Q1
	 *   58..61: buf256_copy@180M (raw, u32, f4, unorm)  -> Q2
	 *   62..65: buf256_dir@220M  (raw, u32, f4, unorm)  -> Q3
	 */
	geoms[0] = (struct rp_geom){ 52, 51, 0u, 0xA100u };
	geoms[1] = (struct rp_geom){ 56, 55, 0u, 0xA200u };
	geoms[2] = (struct rp_geom){ 61, 59, 1u, 0xA300u }; /* R16G16B16A16_UNORM! */
	geoms[3] = (struct rp_geom){ 65, 63, 1u, 0xA400u }; /* R16G16B16A16_UNORM! */

	memset(insts, 0, sizeof(insts));
	for (i = 0; i < 4; i++) {
		insts[i].row0[0] = 1.0f;
		insts[i].row1[1] = 1.0f;
		insts[i].row2[2] = 1.0f;
	}
	insts[0].color[0] = 0.90f; insts[0].color[1] = 0.15f; insts[0].color[2] = 0.15f; insts[0].color[3] = 1.0f; /* Q0 red */
	insts[1].color[0] = 0.15f; insts[1].color[1] = 0.90f; insts[1].color[2] = 0.15f; insts[1].color[3] = 1.0f; /* Q1 green */
	insts[2].color[0] = 0.15f; insts[2].color[1] = 0.30f; insts[2].color[2] = 0.95f; insts[2].color[3] = 1.0f; /* Q2 blue */
	insts[3].color[0] = 0.95f; insts[3].color[1] = 0.85f; insts[3].color[2] = 0.15f; insts[3].color[3] = 1.0f; /* Q3 yellow */

	memset(&fcb, 0, sizeof(fcb));
	fcb.f_inst_buf = 48u;
	fcb.f_geom_buf = 49u;
	memset(&ccb, 0, sizeof(ccb));
	ccb.vp[0] = 1.0f; ccb.vp[5] = 1.0f; ccb.vp[10] = 1.0f; ccb.vp[15] = 1.0f;
	/* clip_plane = (0,0,0,0) -> dot = 0.0 >= 0.0 (exact WickedEngine default!) */
	memset(&ecb, 0, sizeof(ecb));
	ecb.tint[0] = ecb.tint[1] = ecb.tint[2] = ecb.tint[3] = 1.0f;

	if (wk_upload_buf(c, geoms, sizeof(geoms), &geom_buf) ||
	    wk_upload_buf(c, insts, sizeof(insts), &inst_buf) ||
	    wk_upload_buf(c, &fcb, sizeof(fcb), &cb0) ||
	    wk_upload_buf(c, &ccb, sizeof(ccb), &cb1) ||
	    wk_upload_buf(c, &ecb, sizeof(ecb), &cb2))
		goto out;

	{
		D3D12_SHADER_RESOURCE_VIEW_DESC sv;
		D3D12_UNORDERED_ACCESS_VIEW_DESC uv;
		D3D12_DEPTH_STENCIL_VIEW_DESC dsv;
		D3D12_SAMPLER_DESC sd;
		ID3D12Resource *bufs[4] = { buf64, buf256_copy, buf256_copy, buf256_dir };
		UINT64 offs[4] = { OFF64, OFF256_A, OFF256_B, OFF256_C };

		ID3D12Device_CreateRenderTargetView(c->dev, rt_col, NULL, wk_cpu(rtv_h, c->inc_rtv, 0));
		ID3D12Device_CreateRenderTargetView(c->dev, rt_id, NULL, wk_cpu(rtv_h, c->inc_rtv, 1));
		memset(&dsv, 0, sizeof(dsv));
		dsv.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
		dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
		ID3D12Device_CreateDepthStencilView(c->dev, d32s8, &dsv, wk_cpu(dsv_h, c->inc_dsv, 0));

		memset(&uv, 0, sizeof(uv));
		uv.Format = DXGI_FORMAT_R32_TYPELESS;
		uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uv.Buffer.NumElements = 64;
		uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
		ID3D12Device_CreateUnorderedAccessView(c->dev, rb_probe, NULL, &uv, wk_cpu(heap, c->inc_srv, 28));

		memset(&sv, 0, sizeof(sv));
		sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		sv.Format = DXGI_FORMAT_UNKNOWN;
		sv.Buffer.NumElements = 4;
		sv.Buffer.StructureByteStride = sizeof(struct rp_inst);
		ID3D12Device_CreateShaderResourceView(c->dev, inst_buf, &sv, wk_cpu(heap, c->inc_srv, 48));
		sv.Buffer.StructureByteStride = sizeof(struct rp_geom);
		ID3D12Device_CreateShaderResourceView(c->dev, geom_buf, &sv, wk_cpu(heap, c->inc_srv, 49));

		for (i = 0; i < 4; i++) {
			UINT base_slot = 50u + (UINT)i * 4u;
			/* raw ByteAddressBuffer */
			memset(&sv, 0, sizeof(sv));
			sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			sv.Format = DXGI_FORMAT_R32_TYPELESS;
			sv.Buffer.FirstElement = offs[i] / 4u;
			sv.Buffer.NumElements = 256u;
			sv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
			ID3D12Device_CreateShaderResourceView(c->dev, bufs[i], &sv, wk_cpu(heap, c->inc_srv, base_slot + 0));

			/* Buffer<uint> ib_reorder */
			memset(&sv, 0, sizeof(sv));
			sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			sv.Format = DXGI_FORMAT_R32_UINT;
			sv.Buffer.FirstElement = (offs[i] + 4096u) / 4u;
			sv.Buffer.NumElements = 4u;
			ID3D12Device_CreateShaderResourceView(c->dev, bufs[i], &sv, wk_cpu(heap, c->inc_srv, base_slot + 1));

			/* Buffer<float4> R32G32B32A32_FLOAT */
			memset(&sv, 0, sizeof(sv));
			sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			sv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
			sv.Buffer.FirstElement = (offs[i] + 8192u) / 16u;
			sv.Buffer.NumElements = 4u;
			ID3D12Device_CreateShaderResourceView(c->dev, bufs[i], &sv, wk_cpu(heap, c->inc_srv, base_slot + 2));

			/* Buffer<float4> R16G16B16A16_UNORM */
			memset(&sv, 0, sizeof(sv));
			sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			sv.Format = DXGI_FORMAT_R16G16B16A16_UNORM;
			sv.Buffer.FirstElement = (offs[i] + 12288u) / 8u;
			sv.Buffer.NumElements = 4u;
			ID3D12Device_CreateShaderResourceView(c->dev, bufs[i], &sv, wk_cpu(heap, c->inc_srv, base_slot + 3));
		}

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
		D3D12_GPU_VIRTUAL_ADDRESS g0 = ID3D12Resource_GetGPUVirtualAddress(cb0);
		D3D12_GPU_VIRTUAL_ADDRESS g1 = ID3D12Resource_GetGPUVirtualAddress(cb1);
		D3D12_GPU_VIRTUAL_ADDRESS g2 = ID3D12Resource_GetGPUVirtualAddress(cb2);
		D3D12_CPU_DESCRIPTOR_HANDLE r_col = wk_cpu(rtv_h, c->inc_rtv, 0);
		D3D12_CPU_DESCRIPTOR_HANDLE r_id = wk_cpu(rtv_h, c->inc_rtv, 1);
		D3D12_CPU_DESCRIPTOR_HANDLE d0 = wk_cpu(dsv_h, c->inc_dsv, 0);
		UINT probe_slots[3] = { 50u, 54u, 62u };

		/* Upload buf64 and buf256_dir on DIRECT queue */
		ID3D12GraphicsCommandList4_CopyBufferRegion(cl, buf64, OFF64, up_q0, 0, 32768);
		ID3D12GraphicsCommandList4_CopyBufferRegion(cl, buf256_dir, OFF256_C, up_q3, 0, 32768);
		wk_barrier_tr(cl, buf64, D3D12_RESOURCE_STATE_COPY_DEST,
			      D3D12_RESOURCE_STATE_GENERIC_READ);
		wk_barrier_tr(cl, buf256_dir, D3D12_RESOURCE_STATE_COPY_DEST,
			      D3D12_RESOURCE_STATE_GENERIC_READ);
		/* buf256_copy decayed to COMMON after COPY queue submit; transition to GENERIC_READ */
		wk_barrier_tr(cl, buf256_copy, D3D12_RESOURCE_STATE_COMMON,
			      D3D12_RESOURCE_STATE_GENERIC_READ);

		ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 2, heaps);

		/* Step A: Compute probe of raw, Buffer<uint>, Buffer<float4>(f32), Buffer<float4>(unorm16) */
		ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_SetComputeRootConstantBufferView(cl, 1, g0);
		ID3D12GraphicsCommandList4_SetComputeRootConstantBufferView(cl, 2, g1);
		ID3D12GraphicsCommandList4_SetComputeRootConstantBufferView(cl, 3, g2);
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 4, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 5, wk_gpu(smp_h, c->inc_smp, 0));
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 6, wk_gpu(smp_h, c->inc_smp, 0));
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 7, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_probe);
		for (i = 0; i < 3; i++) {
			UINT push[12] = { 0 };
			push[3] = probe_slots[i] + 0;
			push[4] = probe_slots[i] + 1;
			push[5] = probe_slots[i] + 2;
			push[6] = probe_slots[i] + 3;
			push[7] = (UINT)i;
			ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 0, 12, push, 0);
			ID3D12GraphicsCommandList4_Dispatch(cl, 1, 1, 1);
		}
		wk_barrier_uav(cl, rb_probe);

		/* Step B: Prepass (R32_UINT + D32_FLOAT_S8X24_UINT) + Color pass via BeginRenderPass */
		ID3D12GraphicsCommandList4_SetGraphicsRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_SetGraphicsRootConstantBufferView(cl, 1, g0);
		ID3D12GraphicsCommandList4_SetGraphicsRootConstantBufferView(cl, 2, g1);
		ID3D12GraphicsCommandList4_SetGraphicsRootConstantBufferView(cl, 3, g2);
		ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 4, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 5, wk_gpu(smp_h, c->inc_smp, 0));
		ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 6, wk_gpu(smp_h, c->inc_smp, 0));
		ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 7, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_RSSetViewports(cl, 1, &vp);
		ID3D12GraphicsCommandList4_RSSetScissorRects(cl, 1, &sc);
		ID3D12GraphicsCommandList4_IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

		{
			D3D12_RENDER_PASS_RENDER_TARGET_DESC rp_rt;
			D3D12_RENDER_PASS_DEPTH_STENCIL_DESC rp_ds;
			int pass;

			for (pass = 0; pass < 2; pass++) {
				memset(&rp_rt, 0, sizeof(rp_rt));
				rp_rt.cpuDescriptor = (pass == 0) ? r_id : r_col;
				rp_rt.BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR;
				rp_rt.BeginningAccess.Clear.ClearValue = (pass == 0) ? cv_id : cv_c;
				rp_rt.EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;

				memset(&rp_ds, 0, sizeof(rp_ds));
				rp_ds.cpuDescriptor = d0;
				rp_ds.DepthBeginningAccess.Type = (pass == 0)
					? D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR
					: D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_PRESERVE;
				rp_ds.DepthBeginningAccess.Clear.ClearValue = cv_ds;
				rp_ds.DepthEndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
				rp_ds.StencilBeginningAccess = rp_ds.DepthBeginningAccess;
				rp_ds.StencilEndingAccess = rp_ds.DepthEndingAccess;

				ID3D12GraphicsCommandList4_BeginRenderPass(cl, 1, &rp_rt, &rp_ds, D3D12_RENDER_PASS_FLAG_NONE);
				ID3D12GraphicsCommandList4_SetPipelineState(cl, (pass == 0) ? pso_id : pso_col);

				for (i = 0; i < 4; i++) {
					UINT push[12] = { (UINT)i, (UINT)i, 0 };
					D3D12_INDEX_BUFFER_VIEW ibv;

					memset(&ibv, 0, sizeof(ibv));
					if (i == 0) {
						ibv.BufferLocation = ID3D12Resource_GetGPUVirtualAddress(buf64) + OFF64 + 20480u;
						ibv.SizeInBytes = 24u;
						ibv.Format = DXGI_FORMAT_R32_UINT;
					} else if (i == 1) {
						/* Suballocated 16-bit index buffer covering the whole 256 MiB backing! */
						ibv.BufferLocation = ID3D12Resource_GetGPUVirtualAddress(buf256_copy) + OFF256_A + 16384u;
						ibv.SizeInBytes = 24u;
						ibv.Format = DXGI_FORMAT_R16_UINT;
					} else if (i == 2) {
						ibv.BufferLocation = ID3D12Resource_GetGPUVirtualAddress(buf256_copy) + OFF256_B + 16384u;
						ibv.SizeInBytes = 24u;
						ibv.Format = DXGI_FORMAT_R16_UINT;
					} else {
						ibv.BufferLocation = ID3D12Resource_GetGPUVirtualAddress(buf256_dir) + OFF256_C + 16384u;
						ibv.SizeInBytes = 24u;
						ibv.Format = DXGI_FORMAT_R16_UINT;
					}
					ID3D12GraphicsCommandList4_IASetIndexBuffer(cl, &ibv);
					ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 12, push, 0);
					ID3D12GraphicsCommandList4_DrawIndexedInstanced(cl, 6, 1, (i == 0) ? 0u : 6u, 0, 0);
				}
				ID3D12GraphicsCommandList4_EndRenderPass(cl);
			}
		}
	}
	if (wk_run_list(c, cl, "pull_copyq_256m")) goto out;

	if (wk_readback_buf(c, rb_probe, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, sizeof(probe), probe)) goto out;
	rgba = (UINT *)malloc(64u * 64u * 4u);
	ids = (UINT *)malloc(64u * 64u * 4u);
	if (!rgba || !ids ||
	    wk_readback_tex2d_rgba8(c, rt_col, D3D12_RESOURCE_STATE_RENDER_TARGET, 64, 64, rgba) ||
	    wk_readback_tex2d_rgba8(c, rt_id, D3D12_RESOURCE_STATE_RENDER_TARGET, 64, 64, ids))
		goto out;
	wk_out_path(c, "pull_copyq_256m", "ppm", path, sizeof(path));
	wk_write_ppm(path, 64, 64, rgba);

	{
		static const char *const pname[3] = { "64M_direct ", "256M_copyq ", "256M_direct" };
		for (i = 0; i < 3; i++) {
			const uint32_t *p = &probe[i * 12];
			float f4[4], un[4];
			bool ok;

			memcpy(f4, &p[2], 16);
			memcpy(un, &p[6], 16);
			ok = (p[0] == 0x13579BDFu && p[1] == 0u &&
			      fabsf(f4[2] - 0.5f) < 0.01f && fabsf(f4[3] - 1.0f) < 0.01f &&
			      fabsf(un[2] - 0.75f) < 0.01f && fabsf(un[3] - 1.0f) < 0.01f);
			printf("  probe %s [%s]: raw=0x%08x u32=%u f4=(%.2f,%.2f,%.2f,%.2f) un16=(%.2f,%.2f,%.2f,%.2f)\n",
			       pname[i], ok ? "OK" : "DIFF", p[0], p[1],
			       f4[0], f4[1], f4[2], f4[3], un[0], un[1], un[2], un[3]);
			if (!ok) fails++;
		}
	}
	{
		UINT q0 = rgba[16 * 64 + 16], q1 = rgba[16 * 64 + 48], q2 = rgba[48 * 64 + 16], q3 = rgba[48 * 64 + 48];
		UINT id0 = ids[16 * 64 + 16], id1 = ids[16 * 64 + 48], id2 = ids[48 * 64 + 16], id3 = ids[48 * 64 + 48];
		bool ok0 = (q0 & 0xFF) > 200 && ((q0 >> 8) & 0xFF) < 60 && id0 == 0xA100u;
		bool ok1 = ((q1 >> 8) & 0xFF) > 200 && (q1 & 0xFF) < 60 && id1 == 0xA200u;
		bool ok2 = ((q2 >> 16) & 0xFF) > 200 && (q2 & 0xFF) < 60 && id2 == 0xA300u;
		bool ok3 = (q3 & 0xFF) > 200 && ((q3 >> 8) & 0xFF) > 190 && ((q3 >> 16) & 0xFF) < 60 && id3 == 0xA400u;

		printf("  Q0(64M dir f4)     [%s]: rgb=(%u,%u,%u) id=0x%x\n", ok0 ? "OK" : "DIFF", q0 & 255, (q0 >> 8) & 255, (q0 >> 16) & 255, id0);
		printf("  Q1(256M copy f4)   [%s]: rgb=(%u,%u,%u) id=0x%x\n", ok1 ? "OK" : "DIFF", q1 & 255, (q1 >> 8) & 255, (q1 >> 16) & 255, id1);
		printf("  Q2(256M copy un16) [%s]: rgb=(%u,%u,%u) id=0x%x\n", ok2 ? "OK" : "DIFF", q2 & 255, (q2 >> 8) & 255, (q2 >> 16) & 255, id2);
		printf("  Q3(256M dir un16)  [%s]: rgb=(%u,%u,%u) id=0x%x\n", ok3 ? "OK" : "DIFF", q3 & 255, (q3 >> 8) & 255, (q3 >> 16) & 255, id3);
		if (!ok0 || !ok1 || !ok2 || !ok3) fails++;
	}
	if (fails) goto out;
	err = 0;
out:
	free(ids); free(rgba); free(blk);
	if (copy_ev) CloseHandle(copy_ev);
	WK_RELEASE(cl); WK_RELEASE(al);
	WK_RELEASE(copy_cl); WK_RELEASE(copy_al); WK_RELEASE(copy_fence); WK_RELEASE(copy_q);
	WK_RELEASE(rb_probe); WK_RELEASE(d32s8); WK_RELEASE(rt_id); WK_RELEASE(rt_col);
	WK_RELEASE(cb2); WK_RELEASE(cb1); WK_RELEASE(cb0);
	WK_RELEASE(inst_buf); WK_RELEASE(geom_buf);
	WK_RELEASE(up_q3); WK_RELEASE(up_q2); WK_RELEASE(up_q1); WK_RELEASE(up_q0);
	WK_RELEASE(buf256_dir); WK_RELEASE(buf256_copy); WK_RELEASE(buf64);
	WK_RELEASE(dsv_h); WK_RELEASE(rtv_h); WK_RELEASE(smp_h); WK_RELEASE(heap);
	WK_RELEASE(pso_probe); WK_RELEASE(pso_id); WK_RELEASE(pso_col); WK_RELEASE(rs);
	return err;
}

