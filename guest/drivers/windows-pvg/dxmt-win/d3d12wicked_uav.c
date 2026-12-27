// SPDX-License-Identifier: MIT
// Cases uav_formats, mip_array_uav, and sky_lut for d3d12wicked.

#include "d3d12wicked.h"
#include "wicked/wicked_shaders.h"

struct fmt_check {
	const char *label;
	DXGI_FORMAT res_fmt;
	DXGI_FORMAT srv_fmt;
	DXGI_FORMAT uav_fmt;
	int channels; /* 1=R, 2=RG, 3=RGB, 4=RGBA */
	bool is_hdr;
	float tol;
};

static int read_sample_px(struct wk_ctx *c, ID3D12RootSignature *rs, ID3D12PipelineState *pso_rb,
			  ID3D12DescriptorHeap *heap, UINT tex_slot, UINT rb_mode,
			  ID3D12Resource *rb_buf, float out4[4])
{
	ID3D12CommandAllocator *al = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	UINT push[8] = { rb_mode, tex_slot, 0, 0, WK_W, WK_H, 0, 0 };
	float *all = (float *)malloc(WK_W * WK_H * 4u * sizeof(float));
	int err = 1;

	if (!all)
		return 1;
	if (wk_alloc_list(c, &al, &cl))
		goto out;
	ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_rb);
	ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
	ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 1, &heap);
	ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 0, 8, push, 0);
	ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 1, wk_gpu(heap, c->inc_srv, 0));
	ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 2, wk_gpu(heap, c->inc_srv, 0));
	ID3D12GraphicsCommandList4_Dispatch(cl, WK_W / 8, WK_H / 8, 1);
	wk_barrier_uav(cl, rb_buf);
	if (wk_run_list(c, cl, "srv_readback"))
		goto out;
	if (wk_readback_buf(c, rb_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, WK_W * WK_H * 16u, all))
		goto out;
	/* Sample pixel (32, 32): u = 32.5/64 = 0.5078125, v = 32.5/64 = 0.5078125 */
	memcpy(out4, &all[(32u * WK_W + 32u) * 4u], 16u);
	err = 0;
out:
	free(all);
	WK_RELEASE(cl);
	WK_RELEASE(al);
	return err;
}

static bool near4(const float got[4], const float exp[4], int ch, float tol)
{
	int i;

	for (i = 0; i < ch; i++) {
		if (!isfinite(got[i]) || fabsf(got[i] - exp[i]) > tol)
			return false;
	}
	return true;
}

int wk_case_uav_formats(struct wk_ctx *c)
{
	static const struct fmt_check fmts[] = {
		{ "R11G11B10_FLOAT",    DXGI_FORMAT_R11G11B10_FLOAT,    DXGI_FORMAT_R11G11B10_FLOAT,    DXGI_FORMAT_R11G11B10_FLOAT,    3, true,  0.04f },
		{ "R16G16B16A16_FLOAT", DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, 4, true,  0.02f },
		{ "R16G16_FLOAT",       DXGI_FORMAT_R16G16_FLOAT,       DXGI_FORMAT_R16G16_FLOAT,       DXGI_FORMAT_R16G16_FLOAT,       2, true,  0.02f },
		{ "R16_FLOAT",          DXGI_FORMAT_R16_FLOAT,          DXGI_FORMAT_R16_FLOAT,          DXGI_FORMAT_R16_FLOAT,          1, true,  0.02f },
		{ "R8_UNORM",           DXGI_FORMAT_R8_UNORM,           DXGI_FORMAT_R8_UNORM,           DXGI_FORMAT_R8_UNORM,           1, false, 0.02f },
		{ "R10G10B10A2_UNORM",  DXGI_FORMAT_R10G10B10A2_UNORM,  DXGI_FORMAT_R10G10B10A2_UNORM,  DXGI_FORMAT_R10G10B10A2_UNORM,  4, false, 0.03f },
		{ "R8G8B8A8_UNORM",     DXGI_FORMAT_R8G8B8A8_UNORM,     DXGI_FORMAT_R8G8B8A8_UNORM,     DXGI_FORMAT_R8G8B8A8_UNORM,     4, false, 0.02f },
	};
	ID3D12RootSignature *rs = NULL;
	ID3D12PipelineState *pso_f4 = NULL, *pso_h4_60 = NULL, *pso_h4_66 = NULL;
	ID3D12PipelineState *pso_rmw_60 = NULL, *pso_rmw_66 = NULL, *pso_pack = NULL;
	ID3D12PipelineState *pso_rb_60 = NULL, *pso_rb_66 = NULL;
	ID3D12PipelineState *pso_tm_60 = NULL, *pso_tm_66 = NULL;
	ID3D12DescriptorHeap *heap = NULL;
	ID3D12Resource *rb_buf = NULL, *vis_tex = NULL, *exp_buf = NULL;
	UINT *rgba = NULL;
	char path[MAX_PATH];
	int fails = 0;
	UINT fi;
	float u = 32.5f / 64.0f, v = 32.5f / 64.0f;
	float exp_ldr[4] = { 0.1875f + 0.625f * u, 0.25f + 0.5f * v, 0.75f - 0.5f * u, 0.6875f };
	float exp_hdr[4] = { 2.25f + 0.5f * u, 1.375f + 0.25f * v, 0.6875f + 0.25f * (1.0f - u), 0.75f };
	float exp_val = 1.0f;

	if (wk_make_rs_from_blob(c, wk_uav_store_f4_60, sizeof(wk_uav_store_f4_60), &rs))
		goto out;
	if (wk_make_cs_pso(c, rs, wk_uav_store_f4_60, sizeof(wk_uav_store_f4_60), &pso_f4) ||
	    wk_make_cs_pso(c, rs, wk_uav_store_h4_60, sizeof(wk_uav_store_h4_60), &pso_h4_60) ||
	    wk_make_cs_pso(c, rs, wk_uav_rmw_60, sizeof(wk_uav_rmw_60), &pso_rmw_60) ||
	    wk_make_cs_pso(c, rs, wk_uav_pack_r32, sizeof(wk_uav_pack_r32), &pso_pack) ||
	    wk_make_cs_pso(c, rs, wk_srv_readback_60, sizeof(wk_srv_readback_60), &pso_rb_60) ||
	    wk_make_cs_pso(c, rs, wk_tonemap_60, sizeof(wk_tonemap_60), &pso_tm_60))
		goto out;
	if (c->max_sm >= D3D_SHADER_MODEL_6_6) {
		if (wk_make_cs_pso(c, rs, wk_uav_store_h4_66_16, sizeof(wk_uav_store_h4_66_16), &pso_h4_66) ||
		    wk_make_cs_pso(c, rs, wk_uav_rmw_66_16, sizeof(wk_uav_rmw_66_16), &pso_rmw_66) ||
		    wk_make_cs_pso(c, rs, wk_srv_readback_66_16, sizeof(wk_srv_readback_66_16), &pso_rb_66) ||
		    wk_make_cs_pso(c, rs, wk_tonemap_66_16, sizeof(wk_tonemap_66_16), &pso_tm_66))
			goto out;
	}

	/* Heap slots:
	 *   0..3: direct SRV t0..t3
	 *   4..7: direct UAV u0..u3 (u2=vis_tex, u3=rb_buf)
	 *   16..31: bindless scratch SRV/UAV slots */
	if (wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64, TRUE, &heap))
		goto out;
	if (wk_buf(c, &wk_def_heap, WK_W * WK_H * 16u, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &rb_buf) ||
	    wk_tex2d(c, WK_W, WK_H, 1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM,
		     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
		     NULL, &vis_tex) ||
	    wk_upload_buf(c, &exp_val, 4, &exp_buf))
		goto out;
	{
		D3D12_UNORDERED_ACCESS_VIEW_DESC uv;
		D3D12_SHADER_RESOURCE_VIEW_DESC sv;

		memset(&uv, 0, sizeof(uv));
		uv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		ID3D12Device_CreateUnorderedAccessView(c->dev, vis_tex, NULL, &uv, wk_cpu(heap, c->inc_srv, 6));
		ID3D12Device_CreateUnorderedAccessView(c->dev, vis_tex, NULL, &uv, wk_cpu(heap, c->inc_srv, 24));

		memset(&uv, 0, sizeof(uv));
		uv.Format = DXGI_FORMAT_R32_TYPELESS;
		uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uv.Buffer.NumElements = WK_W * WK_H * 4u;
		uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
		ID3D12Device_CreateUnorderedAccessView(c->dev, rb_buf, NULL, &uv, wk_cpu(heap, c->inc_srv, 7));

		memset(&sv, 0, sizeof(sv));
		sv.Format = DXGI_FORMAT_R32_TYPELESS;
		sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		sv.Buffer.NumElements = 1;
		sv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
		ID3D12Device_CreateShaderResourceView(c->dev, exp_buf, &sv, wk_cpu(heap, c->inc_srv, 25));
	}

	/* 1. Per-format UAV store (float4, min16float4 6.0 & 6.6-16bit, narrow h3/f3/f2, RMW partial) + SRV read */
	for (fi = 0; fi < ARRAYSIZE(fmts); fi++) {
		const struct fmt_check *fc = &fmts[fi];
		const float *want = fc->is_hdr ? exp_hdr : exp_ldr;
		ID3D12Resource *tex = NULL;
		D3D12_SHADER_RESOURCE_VIEW_DESC sv;
		D3D12_UNORDERED_ACCESS_VIEW_DESC uv;
		float got[4];
		int vidx;

		if (wk_tex2d(c, WK_W, WK_H, 1, 1, 1, fc->res_fmt,
			     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
			     D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &tex)) {
			printf("  FAIL: create %s\n", fc->label);
			fails++;
			continue;
		}
		memset(&sv, 0, sizeof(sv));
		sv.Format = fc->srv_fmt;
		sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		sv.Texture2D.MipLevels = 1;
		ID3D12Device_CreateShaderResourceView(c->dev, tex, &sv, wk_cpu(heap, c->inc_srv, 0));
		ID3D12Device_CreateShaderResourceView(c->dev, tex, &sv, wk_cpu(heap, c->inc_srv, 1));
		ID3D12Device_CreateShaderResourceView(c->dev, tex, &sv, wk_cpu(heap, c->inc_srv, 16));

		memset(&uv, 0, sizeof(uv));
		uv.Format = fc->uav_fmt;
		uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		ID3D12Device_CreateUnorderedAccessView(c->dev, tex, NULL, &uv, wk_cpu(heap, c->inc_srv, 4));
		ID3D12Device_CreateUnorderedAccessView(c->dev, tex, NULL, &uv, wk_cpu(heap, c->inc_srv, 5));
		ID3D12Device_CreateUnorderedAccessView(c->dev, tex, NULL, &uv, wk_cpu(heap, c->inc_srv, 17));

		/* Variants:
		 * 0: f4 store -> f4 SRV Load
		 * 1: h4(6.0) -> bind_rw_h4 -> h4 SRV SampleLevel
		 * 2: h4(6.0) -> bind_rw_f4 (tonemapCS implicit cast!) -> h4 SRV SampleLevel
		 * 3: h4(6.6 -enable-16bit-types) -> bind_rw_h4 -> h4(6.6-16bit) SRV SampleLevel
		 * 4: h4(6.6 -enable-16bit-types) -> bind_rw_f4 -> h4(6.6-16bit) SRV SampleLevel
		 * 5: narrow h3(6.6-16bit) store (channels >= 3)
		 * 6: partial RMW (load + overwrite G,B preserving R,A; channels >= 3) */
		for (vidx = 0; vidx < 7; vidx++) {
			ID3D12CommandAllocator *al = NULL;
			ID3D12GraphicsCommandList4 *cl = NULL;
			ID3D12PipelineState *spso = pso_f4;
			ID3D12PipelineState *rpso = pso_rb_60;
			UINT push[8] = { 0, 16, 17, 25, WK_W, WK_H, 0, 0 };
			UINT rb_mode = 0;
			float exp_cur[4];
			const char *vname = "f4";
			bool ok;

			memcpy(exp_cur, want, sizeof(exp_cur));
			if (vidx == 0) {
				vname = "f4_60";
				push[0] = fc->is_hdr ? 1u : 0u;
				spso = pso_f4;
				rb_mode = 0;
			} else if (vidx == 1) {
				vname = "h4_rwh4_60";
				push[0] = 0u | (fc->is_hdr ? 16u : 0u);
				spso = pso_h4_60;
				rb_mode = 1;
			} else if (vidx == 2) {
				vname = "h4_rwf4_60";
				push[0] = 1u | (fc->is_hdr ? 16u : 0u);
				spso = pso_h4_60;
				rb_mode = 1;
			} else if (vidx == 3) {
				if (!pso_h4_66) continue;
				vname = "h4_rwh4_66_16";
				push[0] = 0u | (fc->is_hdr ? 16u : 0u);
				spso = pso_h4_66;
				rpso = pso_rb_66;
				rb_mode = 1;
			} else if (vidx == 4) {
				if (!pso_h4_66) continue;
				vname = "h4_rwf4_66_16";
				push[0] = 1u | (fc->is_hdr ? 16u : 0u);
				spso = pso_h4_66;
				rpso = pso_rb_66;
				rb_mode = 1;
			} else if (vidx == 5) {
				if (fc->channels < 3) continue;
				vname = "rmw_gb_60";
				spso = pso_rmw_60;
				push[0] = 0u;
				rb_mode = 0;
				exp_cur[1] = 0.75f;
				exp_cur[2] = 0.375f;
			} else {
				if (fc->channels < 3) continue;
				vname = pso_h4_66 ? "h3_rwh3_66_16" : "h3_rwh3_60";
				push[0] = 2u | (fc->is_hdr ? 16u : 0u);
				spso = pso_h4_66 ? pso_h4_66 : pso_h4_60;
				rpso = pso_h4_66 ? pso_rb_66 : pso_rb_60;
				rb_mode = 1;
			}

			if (wk_alloc_list(c, &al, &cl)) { fails++; break; }
			ID3D12GraphicsCommandList4_SetPipelineState(cl, spso);
			ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
			ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 1, &heap);
			ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 0, 8, push, 0);
			ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 1, wk_gpu(heap, c->inc_srv, 0));
			ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 2, wk_gpu(heap, c->inc_srv, 0));
			ID3D12GraphicsCommandList4_Dispatch(cl, WK_W / 8, WK_H / 8, 1);
			wk_barrier_tr(cl, tex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
				      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			if (wk_run_list(c, cl, vname)) { WK_RELEASE(cl); WK_RELEASE(al); fails++; break; }
			WK_RELEASE(cl); WK_RELEASE(al);

			if (read_sample_px(c, rs, rpso, heap, 16, rb_mode, rb_buf, got)) { fails++; break; }
			/* Transition back to UAV for next variant */
			if (wk_alloc_list(c, &al, &cl)) { fails++; break; }
			wk_barrier_tr(cl, tex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
				      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			if (wk_run_list(c, cl, "back_uav")) { WK_RELEASE(cl); WK_RELEASE(al); fails++; break; }
			WK_RELEASE(cl); WK_RELEASE(al);

			ok = near4(got, exp_cur, (vidx == 6) ? 3 : fc->channels, fc->tol);
			printf("  %-18s %-14s got=(%.3f,%.3f,%.3f,%.3f) exp=(%.3f,%.3f,%.3f,%.3f) %s\n",
			       fc->label, vname, got[0], got[1], got[2], got[3],
			       exp_cur[0], exp_cur[1], exp_cur[2], exp_cur[3], ok ? "OK" : "DIFF!");
			if (!ok)
				fails++;
		}

		/* For R11G11B10_FLOAT, also test exact tonemapCS ACES replica (6.0 & 6.6-16bit) -> vis_tex! */
		if (fc->res_fmt == DXGI_FORMAT_R11G11B10_FLOAT) {
			ID3D12CommandAllocator *al = NULL;
			ID3D12GraphicsCommandList4 *cl = NULL;
			UINT push_s[8] = { 1u, 16, 17, 25, WK_W, WK_H, 0, 0 };
			UINT push_t[8] = { 0u, 16, 24, 25, WK_W, WK_H, 0, 0 };
			int ti;

			for (ti = 0; ti < 2; ti++) {
				ID3D12PipelineState *tpso = (ti == 0) ? pso_tm_60 : pso_tm_66;
				UINT px;
				unsigned r8, g8, b8;

				if (!tpso) continue;
				if (wk_alloc_list(c, &al, &cl)) { fails++; break; }
				ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_f4);
				ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
				ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 1, &heap);
				ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 0, 8, push_s, 0);
				ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 1, wk_gpu(heap, c->inc_srv, 0));
				ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 2, wk_gpu(heap, c->inc_srv, 0));
				ID3D12GraphicsCommandList4_Dispatch(cl, WK_W / 8, WK_H / 8, 1);
				wk_barrier_tr(cl, tex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
					      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				ID3D12GraphicsCommandList4_SetPipelineState(cl, tpso);
				ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 0, 8, push_t, 0);
				ID3D12GraphicsCommandList4_Dispatch(cl, WK_W / 8, WK_H / 8, 1);
				wk_barrier_uav(cl, vis_tex);
				wk_barrier_tr(cl, tex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
					      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				if (wk_run_list(c, cl, "tonemap_aces")) { WK_RELEASE(cl); WK_RELEASE(al); fails++; break; }
				WK_RELEASE(cl); WK_RELEASE(al);

				rgba = (UINT *)malloc(WK_W * WK_H * 4u);
				if (rgba && wk_readback_tex2d_rgba8(c, vis_tex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
								    WK_W, WK_H, rgba) == 0) {
					px = rgba[32u * WK_W + 32u];
					r8 = px & 0xFFu; g8 = (px >> 8) & 0xFFu; b8 = (px >> 16) & 0xFFu;
					printf("  R11G11B10->tonemap %s px(32,32)=(%u,%u,%u) %s\n",
					       ti == 0 ? "cs_6_0" : "cs_6_6_16", r8, g8, b8,
					       (r8 > 150 && g8 > 120 && b8 > 80) ? "OK" : "DIFF!");
					if (!(r8 > 150 && g8 > 120 && b8 > 80))
						fails++;
					if (ti == 0) {
						wk_out_path(c, "uav_formats", "ppm", path, sizeof(path));
						wk_write_ppm(path, WK_W, WK_H, rgba);
					}
				}
				free(rgba);
				rgba = NULL;
			}
		}
		WK_RELEASE(tex);
	}

	/* 2. R32_UINT packed stores via typeless views -> read back as R10G10B10A2_UNORM and R8G8B8A8_UNORM */
	{
		static const struct { const char *n; DXGI_FORMAT res; DXGI_FORMAT srv; UINT mode; } tp[] = {
			{ "R10G10B10A2_TYPELESS<-R32U", DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R10G10B10A2_UNORM, 1 },
			{ "R8G8B8A8_TYPELESS<-R32U",    DXGI_FORMAT_R8G8B8A8_TYPELESS,    DXGI_FORMAT_R8G8B8A8_UNORM,    2 },
		};
		UINT ti;

		for (ti = 0; ti < ARRAYSIZE(tp); ti++) {
			ID3D12Resource *t = NULL;
			ID3D12CommandAllocator *al = NULL;
			ID3D12GraphicsCommandList4 *cl = NULL;
			D3D12_SHADER_RESOURCE_VIEW_DESC sv;
			D3D12_UNORDERED_ACCESS_VIEW_DESC uv;
			UINT push[8] = { tp[ti].mode, 16, 17, 25, WK_W, WK_H, 0, 0 };
			float got[4];
			bool ok;

			if (wk_tex2d(c, WK_W, WK_H, 1, 1, 1, tp[ti].res,
				     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
				     D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &t)) {
				printf("  INFO: %s create failed (skipping)\n", tp[ti].n);
				continue;
			}
			memset(&uv, 0, sizeof(uv));
			uv.Format = DXGI_FORMAT_R32_UINT;
			uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			ID3D12Device_CreateUnorderedAccessView(c->dev, t, NULL, &uv, wk_cpu(heap, c->inc_srv, 17));
			memset(&sv, 0, sizeof(sv));
			sv.Format = tp[ti].srv;
			sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			sv.Texture2D.MipLevels = 1;
			ID3D12Device_CreateShaderResourceView(c->dev, t, &sv, wk_cpu(heap, c->inc_srv, 16));

			if (wk_alloc_list(c, &al, &cl)) { WK_RELEASE(t); fails++; continue; }
			ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_pack);
			ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
			ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 1, &heap);
			ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 0, 8, push, 0);
			ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 1, wk_gpu(heap, c->inc_srv, 0));
			ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 2, wk_gpu(heap, c->inc_srv, 0));
			ID3D12GraphicsCommandList4_Dispatch(cl, WK_W / 8, WK_H / 8, 1);
			wk_barrier_tr(cl, t, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
				      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			if (wk_run_list(c, cl, tp[ti].n)) { WK_RELEASE(cl); WK_RELEASE(al); WK_RELEASE(t); fails++; continue; }
			WK_RELEASE(cl); WK_RELEASE(al);

			if (read_sample_px(c, rs, pso_rb_60, heap, 16, 0, rb_buf, got) == 0) {
				ok = near4(got, exp_ldr, 4, 0.03f);
				printf("  %-28s got=(%.3f,%.3f,%.3f,%.3f) exp=(%.3f,%.3f,%.3f,%.3f) %s\n",
				       tp[ti].n, got[0], got[1], got[2], got[3],
				       exp_ldr[0], exp_ldr[1], exp_ldr[2], exp_ldr[3], ok ? "OK" : "DIFF!");
				if (!ok) fails++;
			} else {
				fails++;
			}
			WK_RELEASE(t);
		}
	}

	/* 3. DXGI_FORMAT_R9G9B9E5_SHAREDEXP SRV reads (f4 & h4) */
	{
		ID3D12Resource *t9 = NULL;
		uint32_t *pix = (uint32_t *)malloc(WK_W * WK_H * 4u);
		D3D12_SHADER_RESOURCE_VIEW_DESC sv;
		float got_f[4], got_h[4];
		float want9[4] = { 1.75f, 0.875f, 0.4375f, 1.0f };
		UINT k;

		if (pix && wk_tex2d(c, WK_W, WK_H, 1, 1, 1, DXGI_FORMAT_R9G9B9E5_SHAREDEXP,
				    D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, NULL, &t9) == 0) {
			uint32_t pk = wk_pack_rgb9e5(want9[0], want9[1], want9[2]);

			for (k = 0; k < WK_W * WK_H; k++) pix[k] = pk;
			if (wk_upload_tex2d(c, t9, D3D12_RESOURCE_STATE_COPY_DEST, WK_W, WK_H, 4, pix) == 0) {
				ID3D12CommandAllocator *al = NULL;
				ID3D12GraphicsCommandList4 *cl = NULL;

				if (wk_alloc_list(c, &al, &cl) == 0) {
					wk_barrier_tr(cl, t9, D3D12_RESOURCE_STATE_COPY_DEST,
						      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					wk_run_list(c, cl, "rgb9e5_tr");
					WK_RELEASE(cl); WK_RELEASE(al);
				}
				memset(&sv, 0, sizeof(sv));
				sv.Format = DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
				sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
				sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				sv.Texture2D.MipLevels = 1;
				ID3D12Device_CreateShaderResourceView(c->dev, t9, &sv, wk_cpu(heap, c->inc_srv, 16));
				if (read_sample_px(c, rs, pso_rb_60, heap, 16, 2, rb_buf, got_f) == 0 &&
				    read_sample_px(c, rs, pso_rb_66 ? pso_rb_66 : pso_rb_60, heap, 16, 1, rb_buf, got_h) == 0) {
					bool ok1 = near4(got_f, want9, 3, 0.03f);
					bool ok2 = near4(got_h, want9, 3, 0.03f);

					printf("  R9G9B9E5_SHAREDEXP f4=(%.3f,%.3f,%.3f) h4=(%.3f,%.3f,%.3f) exp=(%.3f,%.3f,%.3f) %s\n",
					       got_f[0], got_f[1], got_f[2], got_h[0], got_h[1], got_h[2],
					       want9[0], want9[1], want9[2], (ok1 && ok2) ? "OK" : "DIFF!");
					if (!ok1 || !ok2) fails++;
				} else {
					fails++;
				}
			} else {
				fails++;
			}
		} else {
			fails++;
		}
		free(pix);
		WK_RELEASE(t9);
	}

out:
	WK_RELEASE(exp_buf); WK_RELEASE(vis_tex); WK_RELEASE(rb_buf); WK_RELEASE(heap);
	WK_RELEASE(pso_tm_66); WK_RELEASE(pso_tm_60);
	WK_RELEASE(pso_rb_66); WK_RELEASE(pso_rb_60);
	WK_RELEASE(pso_pack); WK_RELEASE(pso_rmw_66); WK_RELEASE(pso_rmw_60);
	WK_RELEASE(pso_h4_66); WK_RELEASE(pso_h4_60); WK_RELEASE(pso_f4);
	WK_RELEASE(rs);
	return fails ? 1 : 0;
}

int wk_case_mip_array_uav(struct wk_ctx *c)
{
	ID3D12RootSignature *rs = NULL;
	ID3D12PipelineState *pso_mip = NULL, *pso_arr = NULL, *pso_vol = NULL, *pso_cmp = NULL;
	ID3D12DescriptorHeap *heap = NULL;
	ID3D12Resource *t_mip = NULL, *t_arr = NULL, *t_vol = NULL, *t_out = NULL;
	ID3D12CommandAllocator *al = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	UINT *rgba = NULL;
	char path[MAX_PATH];
	UINT s, m;
	int err = 1;

	if (wk_make_rs_from_blob(c, wk_mip_write, sizeof(wk_mip_write), &rs) ||
	    wk_make_cs_pso(c, rs, wk_mip_write, sizeof(wk_mip_write), &pso_mip) ||
	    wk_make_cs_pso(c, rs, wk_array_write, sizeof(wk_array_write), &pso_arr) ||
	    wk_make_cs_pso(c, rs, wk_vol3d_write, sizeof(wk_vol3d_write), &pso_vol) ||
	    wk_make_cs_pso(c, rs, wk_mip_comp, sizeof(wk_mip_comp), &pso_cmp) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64, TRUE, &heap))
		goto out;
	if (wk_tex2d(c, 64, 64, 1, 5, 1, DXGI_FORMAT_R32_FLOAT,
		     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &t_mip) ||
	    wk_tex2d(c, 32, 32, 6, 1, 1, DXGI_FORMAT_R11G11B10_FLOAT,
		     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &t_arr) ||
	    wk_tex3d(c, 16, 16, 16, DXGI_FORMAT_R16G16B16A16_FLOAT,
		     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &t_vol) ||
	    wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM,
		     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &t_out))
		goto out;

	/* Table 0 (base 0): t0..t3 = slots 0..3, u0..u7 = slots 4..11 */
	{
		D3D12_SHADER_RESOURCE_VIEW_DESC sv;
		D3D12_UNORDERED_ACCESS_VIEW_DESC uv;

		memset(&sv, 0, sizeof(sv));
		sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		sv.Format = DXGI_FORMAT_R32_FLOAT;
		sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		sv.Texture2D.MipLevels = 5;
		ID3D12Device_CreateShaderResourceView(c->dev, t_mip, &sv, wk_cpu(heap, c->inc_srv, 0));

		sv.Format = DXGI_FORMAT_R11G11B10_FLOAT;
		sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
		sv.Texture2DArray.MipLevels = 1;
		sv.Texture2DArray.ArraySize = 6;
		ID3D12Device_CreateShaderResourceView(c->dev, t_arr, &sv, wk_cpu(heap, c->inc_srv, 1));

		sv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
		sv.Texture3D.MipLevels = 1;
		ID3D12Device_CreateShaderResourceView(c->dev, t_vol, &sv, wk_cpu(heap, c->inc_srv, 2));

		for (m = 0; m < 5; m++) {
			memset(&uv, 0, sizeof(uv));
			uv.Format = DXGI_FORMAT_R32_FLOAT;
			uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			uv.Texture2D.MipSlice = m;
			ID3D12Device_CreateUnorderedAccessView(c->dev, t_mip, NULL, &uv, wk_cpu(heap, c->inc_srv, 4 + m));
		}
		memset(&uv, 0, sizeof(uv));
		uv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		ID3D12Device_CreateUnorderedAccessView(c->dev, t_out, NULL, &uv, wk_cpu(heap, c->inc_srv, 11));
	}

	/* Write 5 mips */
	if (wk_alloc_list(c, &al, &cl))
		goto out;
	ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_mip);
	ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
	ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 1, &heap);
	ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 1, wk_gpu(heap, c->inc_srv, 0));
	ID3D12GraphicsCommandList4_Dispatch(cl, 8, 8, 1);
	if (wk_run_list(c, cl, "mip_write"))
		goto out;
	WK_RELEASE(cl); WK_RELEASE(al);

	/* Write each of 6 array slices via single-slice UAV (FirstArraySlice=s, ArraySize=1) */
	for (s = 0; s < 6; s++) {
		D3D12_UNORDERED_ACCESS_VIEW_DESC uv;
		UINT push[8] = { 32, 32, s, 0, 0, 0, 0, 0 };

		memset(&uv, 0, sizeof(uv));
		uv.Format = DXGI_FORMAT_R11G11B10_FLOAT;
		uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
		uv.Texture2DArray.FirstArraySlice = s;
		uv.Texture2DArray.ArraySize = 1;
		ID3D12Device_CreateUnorderedAccessView(c->dev, t_arr, NULL, &uv, wk_cpu(heap, c->inc_srv, 9));
		if (wk_alloc_list(c, &al, &cl)) goto out;
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_arr);
		ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 1, &heap);
		ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 0, 8, push, 0);
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 1, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_Dispatch(cl, 4, 4, 1);
		if (wk_run_list(c, cl, "arr_slice")) goto out;
		WK_RELEASE(cl); WK_RELEASE(al);
	}

	/* Write 3D volume in two W-slice ranges (0..7 and 8..15) */
	for (s = 0; s < 16; s += 8) {
		D3D12_UNORDERED_ACCESS_VIEW_DESC uv;
		UINT push[8] = { 16, 16, s, 0, 0, 0, 0, 0 };

		memset(&uv, 0, sizeof(uv));
		uv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
		uv.Texture3D.FirstWSlice = s;
		uv.Texture3D.WSize = 8;
		ID3D12Device_CreateUnorderedAccessView(c->dev, t_vol, NULL, &uv, wk_cpu(heap, c->inc_srv, 10));
		if (wk_alloc_list(c, &al, &cl)) goto out;
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_vol);
		ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 1, &heap);
		ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 0, 8, push, 0);
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 1, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_Dispatch(cl, 4, 4, 2);
		if (wk_run_list(c, cl, "vol3d_slice")) goto out;
		WK_RELEASE(cl); WK_RELEASE(al);
	}

	/* Composite all mips, 6 array slices, and 3D volume */
	if (wk_alloc_list(c, &al, &cl)) goto out;
	wk_barrier_tr(cl, t_mip, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	wk_barrier_tr(cl, t_arr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	wk_barrier_tr(cl, t_vol, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_cmp);
	ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
	ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 1, &heap);
	ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 1, wk_gpu(heap, c->inc_srv, 0));
	ID3D12GraphicsCommandList4_Dispatch(cl, 8, 8, 1);
	wk_barrier_uav(cl, t_out);
	if (wk_run_list(c, cl, "mip_comp")) goto out;

	rgba = (UINT *)malloc(64u * 64u * 4u);
	if (!rgba || wk_readback_tex2d_rgba8(c, t_out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 64, 64, rgba))
		goto out;
	wk_out_path(c, "mip_array_uav", "ppm", path, sizeof(path));
	wk_write_ppm(path, 64, 64, rgba);
	{
		UINT p_m0 = rgba[16 * 64 + 2], p_m4 = rgba[16 * 64 + 26];
		UINT p_s1 = rgba[16 * 64 + 38], p_s4 = rgba[16 * 64 + 54];
		UINT p_v0 = rgba[48 * 64 + 8], p_v1 = rgba[48 * 64 + 56];

		printf("  mip0=(%u,%u,%u) mip4=(%u,%u,%u) arr1=(%u,%u,%u) arr4=(%u,%u,%u) vol0=(%u,%u,%u) vol1=(%u,%u,%u)\n",
		       p_m0 & 255, (p_m0 >> 8) & 255, (p_m0 >> 16) & 255,
		       p_m4 & 255, (p_m4 >> 8) & 255, (p_m4 >> 16) & 255,
		       p_s1 & 255, (p_s1 >> 8) & 255, (p_s1 >> 16) & 255,
		       p_s4 & 255, (p_s4 >> 8) & 255, (p_s4 >> 16) & 255,
		       p_v0 & 255, (p_v0 >> 8) & 255, (p_v0 >> 16) & 255,
		       p_v1 & 255, (p_v1 >> 8) & 255, (p_v1 >> 16) & 255);
		if ((p_m4 & 255) <= (p_m0 & 255) + 100 || ((p_s4 >> 16) & 255) < 180 || ((p_v1 >> 16) & 255) < 180)
			goto out;
	}
	err = 0;
out:
	free(rgba);
	WK_RELEASE(cl); WK_RELEASE(al);
	WK_RELEASE(t_out); WK_RELEASE(t_vol); WK_RELEASE(t_arr); WK_RELEASE(t_mip);
	WK_RELEASE(heap);
	WK_RELEASE(pso_cmp); WK_RELEASE(pso_vol); WK_RELEASE(pso_arr); WK_RELEASE(pso_mip);
	WK_RELEASE(rs);
	return err;
}

int wk_case_sky_lut(struct wk_ctx *c)
{
	ID3D12RootSignature *rs_sky = NULL, *rs_uav = NULL;
	ID3D12PipelineState *pso_tr = NULL, *pso_vw = NULL, *pso_gfx = NULL;
	ID3D12PipelineState *pso_rb = NULL, *pso_tm60 = NULL, *pso_tm66 = NULL;
	ID3D12DescriptorHeap *heap = NULL, *rtv_heap = NULL;
	ID3D12Resource *t_trans = NULL, *t_view = NULL, *t_hdr = NULL;
	ID3D12Resource *t_sdr = NULL, *rb_buf = NULL, *exp_buf = NULL;
	ID3D12CommandAllocator *al = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	UINT *rgba = NULL;
	char path[MAX_PATH];
	float exp_val = 1.0f;
	int fails = 0;

	if (wk_make_rs_from_blob(c, wk_sky_trans, sizeof(wk_sky_trans), &rs_sky) ||
	    wk_make_rs_from_blob(c, wk_tonemap_60, sizeof(wk_tonemap_60), &rs_uav) ||
	    wk_make_cs_pso(c, rs_sky, wk_sky_trans, sizeof(wk_sky_trans), &pso_tr) ||
	    wk_make_cs_pso(c, rs_sky, wk_sky_view, sizeof(wk_sky_view), &pso_vw) ||
	    wk_make_cs_pso(c, rs_uav, wk_srv_readback_60, sizeof(wk_srv_readback_60), &pso_rb) ||
	    wk_make_cs_pso(c, rs_uav, wk_tonemap_60, sizeof(wk_tonemap_60), &pso_tm60))
		goto out;
	if (c->max_sm >= D3D_SHADER_MODEL_6_6 &&
	    wk_make_cs_pso(c, rs_uav, wk_tonemap_66_16, sizeof(wk_tonemap_66_16), &pso_tm66))
		goto out;

	{
		D3D12_GRAPHICS_PIPELINE_STATE_DESC gd;

		memset(&gd, 0, sizeof(gd));
		gd.pRootSignature = rs_sky;
		gd.VS.pShaderBytecode = wk_vs_sky_fs;
		gd.VS.BytecodeLength = sizeof(wk_vs_sky_fs);
		gd.PS.pShaderBytecode = wk_ps_sky_dyn;
		gd.PS.BytecodeLength = sizeof(wk_ps_sky_dyn);
		gd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		gd.SampleMask = UINT_MAX;
		gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		gd.NumRenderTargets = 1;
		gd.RTVFormats[0] = DXGI_FORMAT_R11G11B10_FLOAT;
		gd.SampleDesc.Count = 1;
		WK_CHECK("sky gfx PSO", ID3D12Device_CreateGraphicsPipelineState(c->dev, &gd, &IID_ID3D12PipelineState, (void **)&pso_gfx));
	}

	if (wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64, TRUE, &heap) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4, FALSE, &rtv_heap))
		goto out;
	if (wk_tex2d(c, 64, 32, 1, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT,
		     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &t_trans) ||
	    wk_tex2d(c, 64, 32, 1, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT,
		     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &t_view) ||
	    wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R11G11B10_FLOAT,
		     D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		     D3D12_RESOURCE_STATE_RENDER_TARGET, NULL, &t_hdr) ||
	    wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM,
		     D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &t_sdr) ||
	    wk_buf(c, &wk_def_heap, 64u * 64u * 16u, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &rb_buf) ||
	    wk_upload_buf(c, &exp_val, 4, &exp_buf))
		goto out;

	{
		D3D12_SHADER_RESOURCE_VIEW_DESC sv;
		D3D12_UNORDERED_ACCESS_VIEW_DESC uv;

		/* Direct table for UAV_RS at 0..7: u2=t_sdr(6), u3=rb_buf(7) */
		memset(&uv, 0, sizeof(uv));
		uv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		ID3D12Device_CreateUnorderedAccessView(c->dev, t_sdr, NULL, &uv, wk_cpu(heap, c->inc_srv, 6));
		ID3D12Device_CreateUnorderedAccessView(c->dev, t_sdr, NULL, &uv, wk_cpu(heap, c->inc_srv, 44));

		memset(&uv, 0, sizeof(uv));
		uv.Format = DXGI_FORMAT_R32_TYPELESS;
		uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uv.Buffer.NumElements = 64u * 64u * 4u;
		uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
		ID3D12Device_CreateUnorderedAccessView(c->dev, rb_buf, NULL, &uv, wk_cpu(heap, c->inc_srv, 7));

		/* Sky stage 1 table at base 12 (t3=15, u7=23) */
		memset(&uv, 0, sizeof(uv));
		uv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		ID3D12Device_CreateUnorderedAccessView(c->dev, t_trans, NULL, &uv, wk_cpu(heap, c->inc_srv, 23));

		/* Sky stage 2 table at base 24 (t3=27=t_trans SRV, u7=35=t_view UAV) */
		memset(&sv, 0, sizeof(sv));
		sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		sv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		sv.Texture2D.MipLevels = 1;
		ID3D12Device_CreateShaderResourceView(c->dev, t_trans, &sv, wk_cpu(heap, c->inc_srv, 27));
		ID3D12Device_CreateShaderResourceView(c->dev, t_trans, &sv, wk_cpu(heap, c->inc_srv, 40));
		ID3D12Device_CreateUnorderedAccessView(c->dev, t_view, NULL, &uv, wk_cpu(heap, c->inc_srv, 35));

		/* Sky stage 3 gfx table at base 36 (t3=39=t_view SRV) */
		ID3D12Device_CreateShaderResourceView(c->dev, t_view, &sv, wk_cpu(heap, c->inc_srv, 39));
		ID3D12Device_CreateShaderResourceView(c->dev, t_view, &sv, wk_cpu(heap, c->inc_srv, 41));

		/* Bindless SRV for t_hdr at 42, raw exp_buf at 43 */
		sv.Format = DXGI_FORMAT_R11G11B10_FLOAT;
		ID3D12Device_CreateShaderResourceView(c->dev, t_hdr, &sv, wk_cpu(heap, c->inc_srv, 42));
		memset(&sv, 0, sizeof(sv));
		sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		sv.Format = DXGI_FORMAT_R32_TYPELESS;
		sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		sv.Buffer.NumElements = 1;
		sv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
		ID3D12Device_CreateShaderResourceView(c->dev, exp_buf, &sv, wk_cpu(heap, c->inc_srv, 43));

		ID3D12Device_CreateRenderTargetView(c->dev, t_hdr, NULL, wk_cpu(rtv_heap, c->inc_rtv, 0));
	}

	/* Run stages 1 -> 2 -> 3 */
	if (wk_alloc_list(c, &al, &cl)) goto out;
	ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 1, &heap);
	ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs_sky);

	/* Stage 1: transmittanceLUT */
	ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_tr);
	ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 1, wk_gpu(heap, c->inc_srv, 12));
	ID3D12GraphicsCommandList4_Dispatch(cl, 8, 4, 1);
	wk_barrier_tr(cl, t_trans, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

	/* Stage 2: skyViewLUT */
	ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_vw);
	ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 1, wk_gpu(heap, c->inc_srv, 24));
	ID3D12GraphicsCommandList4_Dispatch(cl, 8, 4, 1);
	wk_barrier_tr(cl, t_view, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);

	/* Stage 3: skyPS_dynamic -> t_hdr (R11G11B10_FLOAT) */
	{
		D3D12_VIEWPORT vp = { 0, 0, 64, 64, 0, 1 };
		D3D12_RECT sc = { 0, 0, 64, 64 };
		D3D12_CPU_DESCRIPTOR_HANDLE rtv = wk_cpu(rtv_heap, c->inc_rtv, 0);

		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_gfx);
		ID3D12GraphicsCommandList4_SetGraphicsRootSignature(cl, rs_sky);
		ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 1, wk_gpu(heap, c->inc_srv, 36));
		ID3D12GraphicsCommandList4_RSSetViewports(cl, 1, &vp);
		ID3D12GraphicsCommandList4_RSSetScissorRects(cl, 1, &sc);
		ID3D12GraphicsCommandList4_OMSetRenderTargets(cl, 1, &rtv, FALSE, NULL);
		ID3D12GraphicsCommandList4_IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ID3D12GraphicsCommandList4_DrawInstanced(cl, 3, 1, 0, 0);
	}
	wk_barrier_tr(cl, t_hdr, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	if (wk_run_list(c, cl, "sky_stages123")) goto out;
	WK_RELEASE(cl); WK_RELEASE(al);

	/* Probe intermediate stages via cs_srv_readback */
	{
		float s_tr[4], s_vw[4], s_hd[4];

		if (read_sample_px(c, rs_uav, pso_rb, heap, 40, 2, rb_buf, s_tr) ||
		    read_sample_px(c, rs_uav, pso_rb, heap, 41, 2, rb_buf, s_vw) ||
		    read_sample_px(c, rs_uav, pso_rb, heap, 42, 1, rb_buf, s_hd)) {
			fails++;
			goto out;
		}
		printf("  stage1 transLUT(32,16)=(%.3f,%.3f,%.3f)\n", s_tr[0], s_tr[1], s_tr[2]);
		printf("  stage2 skyView (32,16)=(%.3f,%.3f,%.3f)\n", s_vw[0], s_vw[1], s_vw[2]);
		printf("  stage3 rtHdr   (32,32)=(%.3f,%.3f,%.3f)\n", s_hd[0], s_hd[1], s_hd[2]);
		if (s_tr[1] < 0.05f || s_tr[2] < 0.01f || s_vw[2] <= s_vw[0] || s_hd[2] < 0.1f)
			fails++;
	}

	/* Stage 4: tonemapCS (both cs_6_0 and cs_6_6 -enable-16bit-types) */
	{
		int ti;

		for (ti = 0; ti < 2; ti++) {
			ID3D12PipelineState *tpso = (ti == 0) ? pso_tm60 : pso_tm66;
			UINT push[8] = { 0, 42, 44, 43, 64, 64, 0, 0 };
			UINT p_sky, p_sun, p_cld;

			if (!tpso) continue;
			if (wk_alloc_list(c, &al, &cl)) { fails++; break; }
			ID3D12GraphicsCommandList4_SetPipelineState(cl, tpso);
			ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs_uav);
			ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 1, &heap);
			ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 0, 8, push, 0);
			ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 1, wk_gpu(heap, c->inc_srv, 0));
			ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 2, wk_gpu(heap, c->inc_srv, 0));
			ID3D12GraphicsCommandList4_Dispatch(cl, 8, 8, 1);
			wk_barrier_uav(cl, t_sdr);
			if (wk_run_list(c, cl, "sky_tonemap")) { WK_RELEASE(cl); WK_RELEASE(al); fails++; break; }
			WK_RELEASE(cl); WK_RELEASE(al);

			rgba = (UINT *)malloc(64u * 64u * 4u);
			if (rgba && wk_readback_tex2d_rgba8(c, t_sdr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, 64, 64, rgba) == 0) {
				p_sky = rgba[12 * 64 + 12];
				p_sun = rgba[16 * 64 + 48];
				p_cld = rgba[26 * 64 + 19];
				printf("  stage4 tonemap(%s): sky=(%u,%u,%u) sun=(%u,%u,%u) cloud=(%u,%u,%u)\n",
				       ti == 0 ? "cs_6_0" : "cs_6_6_16",
				       p_sky & 255, (p_sky >> 8) & 255, (p_sky >> 16) & 255,
				       p_sun & 255, (p_sun >> 8) & 255, (p_sun >> 16) & 255,
				       p_cld & 255, (p_cld >> 8) & 255, (p_cld >> 16) & 255);
				if (((p_sky >> 16) & 255) <= (p_sky & 255) || ((p_sun >> 8) & 255) < 180 || ((p_cld >> 8) & 255) < 150)
					fails++;
				if (ti == 0) {
					wk_out_path(c, "sky_lut", "ppm", path, sizeof(path));
					wk_write_ppm(path, 64, 64, rgba);
				}
			} else {
				fails++;
			}
			free(rgba);
			rgba = NULL;
		}
	}

out:
	free(rgba);
	WK_RELEASE(cl); WK_RELEASE(al);
	WK_RELEASE(exp_buf); WK_RELEASE(rb_buf); WK_RELEASE(t_sdr); WK_RELEASE(t_hdr);
	WK_RELEASE(t_view); WK_RELEASE(t_trans);
	WK_RELEASE(rtv_heap); WK_RELEASE(heap);
	WK_RELEASE(pso_tm66); WK_RELEASE(pso_tm60); WK_RELEASE(pso_rb);
	WK_RELEASE(pso_gfx); WK_RELEASE(pso_vw); WK_RELEASE(pso_tr);
	WK_RELEASE(rs_uav); WK_RELEASE(rs_sky);
	return fails ? 1 : 0;
}
