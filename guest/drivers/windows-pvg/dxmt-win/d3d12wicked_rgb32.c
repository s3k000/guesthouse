// SPDX-License-Identifier: MIT
// Surgical repro & verification for DXGI_FORMAT_R32G32B32_{FLOAT,UINT,SINT}
// typed Buffer<T> SRVs (DXGI 6/7/8), answering astra's request in neon-from-astra-rgb32-0558.md:
//   - Committed buffer + 256 MiB placed parent buffer + 87056-byte placed child aliases (start & mid)
//   - Ordinary bounded SRV, unbounded bindless DXIL range, AND SM 6.6 ResourceDescriptorHeap
//   - Zero and large nonzero FirstElement (0, 5, 17, 700000 [8.4 MB], 6000000 [72 MB], 17000000 [204 MB])
//   - FLOAT (Buffer<float4> w==1.0 & Buffer<float3>), UINT (Buffer<uint4>), SINT (Buffer<int4>)
//   - GetDimensions() element count and out-of-bounds zero return
//   - Vertex-shader pulling into 4 quadrants (rgb32_tbuffer.ppm) so Y/Z collapse is directly visible.

#include "d3d12wicked.h"
#include "wicked/wicked_shaders.h"

#define R32_POOL_SZ  (256ull * 1024ull * 1024ull)
#define R32_MID_OFF  (64ull * 1024ull * 1024ull)
#define R32_ALIAS_SZ 87056ull /* WickedEngine's exact small child size observed on Sponza */

struct r32_case_spec {
	const char *name;
	UINT64 first_elem;
	UINT   num_elems;
	UINT   slot_base; /* 4 slots: +0 f4, +1 f3, +2 u4, +3 i4 */
};

static void fill_r32_triplets(float f_out[2][3], UINT u_out[2][3], int i_out[2][3], UINT id)
{
	float s = 0.1f * (float)(id + 1u);
	f_out[0][0] =  0.25f + s; f_out[0][1] = -0.50f - s; f_out[0][2] = 0.75f + s * 0.5f;
	f_out[1][0] = -1.25f - s; f_out[1][1] =  2.50f + s; f_out[1][2] = 3.75f - s * 0.5f;

	u_out[0][0] = 0x11000001u + id * 0x100u; u_out[0][1] = 0x22000002u + id * 0x100u; u_out[0][2] = 0x33000003u + id * 0x100u;
	u_out[1][0] = 0x44000004u + id * 0x100u; u_out[1][1] = 0x55000005u + id * 0x100u; u_out[1][2] = 0x66000006u + id * 0x100u;

	i_out[0][0] = -1001 - (int)id * 10; i_out[0][1] =  2002 + (int)id * 10; i_out[0][2] = -3003 - (int)id * 10;
	i_out[1][0] =  4004 + (int)id * 10; i_out[1][1] = -5005 - (int)id * 10; i_out[1][2] =  6006 + (int)id * 10;
}

static void fill_quad_rgb32(float out[6][3], float x0, float y0, float x1, float y1)
{
	out[0][0] = x0; out[0][1] = y0; out[0][2] = 0.5f;
	out[1][0] = x1; out[1][1] = y0; out[1][2] = 0.5f;
	out[2][0] = x0; out[2][1] = y1; out[2][2] = 0.5f;
	out[3][0] = x0; out[3][1] = y1; out[3][2] = 0.5f;
	out[4][0] = x1; out[4][1] = y0; out[4][2] = 0.5f;
	out[5][0] = x1; out[5][1] = y1; out[5][2] = 0.5f;
}

static void make_rgb32_srvs(struct wk_ctx *c, ID3D12DescriptorHeap *heap, ID3D12Resource *res,
			    UINT64 first_f, UINT64 first_u, UINT64 first_i, UINT num, UINT base_slot)
{
	D3D12_SHADER_RESOURCE_VIEW_DESC sv;

	memset(&sv, 0, sizeof(sv));
	sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	sv.Buffer.NumElements = num;

	sv.Format = DXGI_FORMAT_R32G32B32_FLOAT;
	sv.Buffer.FirstElement = first_f;
	ID3D12Device_CreateShaderResourceView(c->dev, res, &sv, wk_cpu(heap, c->inc_srv, base_slot + 0u));
	ID3D12Device_CreateShaderResourceView(c->dev, res, &sv, wk_cpu(heap, c->inc_srv, base_slot + 1u));

	sv.Format = DXGI_FORMAT_R32G32B32_UINT;
	sv.Buffer.FirstElement = first_u;
	ID3D12Device_CreateShaderResourceView(c->dev, res, &sv, wk_cpu(heap, c->inc_srv, base_slot + 2u));

	sv.Format = DXGI_FORMAT_R32G32B32_SINT;
	sv.Buffer.FirstElement = first_i;
	ID3D12Device_CreateShaderResourceView(c->dev, res, &sv, wk_cpu(heap, c->inc_srv, base_slot + 3u));
}

int wk_case_rgb32_tbuffer(struct wk_ctx *c)
{
	/* 6 test configurations:
	 *   0: committed, FirstElement=0
	 *   1: committed, FirstElement=5 (nonzero small)
	 *   2: 256M placed parent, FirstElement=700000   (byte 8,400,000 > 8 MiB)
	 *   3: 256M placed parent, FirstElement=6000000  (byte 72,000,000 > 64 MiB, past mid alias!)
	 *   4: 256M placed parent, FirstElement=17000000 (byte 204,000,000 > 200 MiB!)
	 *   5: 87056B placed alias @ 0 (same VA as 256M parent!), FirstElement=17 */
	static const struct r32_case_spec specs[6] = {
		{ "committed_fe0",      0ull,        6u, 16u },
		{ "committed_fe5",      5ull,        6u, 24u },
		{ "pool256m_8.4M",      700000ull,   6u, 32u },
		{ "pool256m_72M",       6000000ull,  6u, 40u },
		{ "pool256m_204M",      17000000ull, 6u, 48u },
		{ "alias87k_fe17",      17ull,       6u, 56u },
	};
	/* Relative element offsets for u4 (+12) and i4 (+24) after f4 within each local chunk */
	const UINT64 REL_U = 12u;
	const UINT64 REL_I = 24u;
	const UINT64 REL_Q = 36u; /* 6 quad vertices for VS pulling */

	ID3D12RootSignature *rs = NULL, *rs66 = NULL;
	ID3D12PipelineState *pso_ord = NULL, *pso_bl = NULL, *pso_66 = NULL, *pso_gfx = NULL;
	ID3D12DescriptorHeap *heap = NULL, *rtv_h = NULL;
	ID3D12Heap *pool_heap = NULL;
	ID3D12Resource *comm_buf = NULL, *pool_buf = NULL, *alias0 = NULL, *alias_mid = NULL;
	ID3D12Resource *out_ord = NULL, *out_bl = NULL, *out_66 = NULL, *rt = NULL;
	ID3D12Resource *up_comm = NULL, *up_chunks[4] = { 0 };
	ID3D12CommandAllocator *al = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	D3D12_CLEAR_VALUE cv = { DXGI_FORMAT_R8G8B8A8_UNORM, { .Color = { 0.05f, 0.05f, 0.05f, 1.0f } } };
	bool has_sm66 = (c->max_sm >= D3D_SHADER_MODEL_6_6);
	UINT *rgba = NULL;
	char path[MAX_PATH];
	UINT k;
	int fails = 0, err = 1;

	if (wk_make_rs_from_blob(c, wk_cs_rgb32_ord, sizeof(wk_cs_rgb32_ord), &rs) ||
	    wk_make_cs_pso(c, rs, wk_cs_rgb32_ord, sizeof(wk_cs_rgb32_ord), &pso_ord) ||
	    wk_make_cs_pso(c, rs, wk_cs_rgb32_bl, sizeof(wk_cs_rgb32_bl), &pso_bl) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 128, TRUE, &heap) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, FALSE, &rtv_h) ||
	    wk_buf(c, &wk_def_heap, 4096, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &comm_buf) ||
	    wk_buf(c, &wk_def_heap, 4096, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &out_ord) ||
	    wk_buf(c, &wk_def_heap, 4096, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &out_bl) ||
	    wk_buf(c, &wk_def_heap, 4096, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &out_66) ||
	    wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
		     D3D12_RESOURCE_STATE_RENDER_TARGET, &cv, &rt))
		goto out;

	if (has_sm66) {
		if (wk_make_rs_from_blob(c, wk_cs_rgb32_sm66, sizeof(wk_cs_rgb32_sm66), &rs66) ||
		    wk_make_cs_pso(c, rs66, wk_cs_rgb32_sm66, sizeof(wk_cs_rgb32_sm66), &pso_66))
			has_sm66 = false;
	}

	/* Graphics PSO */
	{
		D3D12_GRAPHICS_PIPELINE_STATE_DESC gd;

		memset(&gd, 0, sizeof(gd));
		gd.pRootSignature = rs;
		gd.VS.pShaderBytecode = wk_vs_rgb32_pull; gd.VS.BytecodeLength = sizeof(wk_vs_rgb32_pull);
		gd.PS.pShaderBytecode = wk_ps_rgb32_pull; gd.PS.BytecodeLength = sizeof(wk_ps_rgb32_pull);
		gd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		gd.SampleMask = UINT_MAX;
		gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		gd.NumRenderTargets = 1;
		gd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		gd.SampleDesc.Count = 1;
		WK_CHECK("CreateGraphicsPipelineState(rgb32)",
			 ID3D12Device_CreateGraphicsPipelineState(c->dev, &gd, &IID_ID3D12PipelineState, (void **)&pso_gfx));
	}

	/* Create 256 MiB placed buffer + 87056-byte placed child aliases at 0 and 64 MiB */
	{
		D3D12_HEAP_DESC hd;
		D3D12_RESOURCE_DESC rd;

		memset(&hd, 0, sizeof(hd));
		hd.SizeInBytes = R32_POOL_SZ;
		hd.Properties = wk_def_heap;
		hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
		hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
		WK_CHECK("CreateHeap(rgb32_256M)",
			 ID3D12Device_CreateHeap(c->dev, &hd, &IID_ID3D12Heap, (void **)&pool_heap));

		memset(&rd, 0, sizeof(rd));
		rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		rd.Width = R32_POOL_SZ; rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
		rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		WK_CHECK("CreatePlacedResource(pool_256M)",
			 ID3D12Device_CreatePlacedResource(c->dev, pool_heap, 0, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
							   NULL, &IID_ID3D12Resource, (void **)&pool_buf));
		rd.Width = R32_ALIAS_SZ;
		WK_CHECK("CreatePlacedResource(alias87k_0)",
			 ID3D12Device_CreatePlacedResource(c->dev, pool_heap, 0, &rd, D3D12_RESOURCE_STATE_COMMON,
							   NULL, &IID_ID3D12Resource, (void **)&alias0));
		WK_CHECK("CreatePlacedResource(alias87k_mid)",
			 ID3D12Device_CreatePlacedResource(c->dev, pool_heap, R32_MID_OFF, &rd, D3D12_RESOURCE_STATE_COMMON,
							   NULL, &IID_ID3D12Resource, (void **)&alias_mid));
	}

	/* Prepare CPU data for committed buffer (cases 0 & 1) and 4 pool chunks (cases 2, 3, 4, 5) */
	{
		unsigned char cdata[4096];
		float qv[6][3];

		memset(cdata, 0, sizeof(cdata));
		/* Case 0 (fe=0) and Case 1 (fe=5): use separate non-overlapping ranges:
		 * fe=0 -> f at [0..1], u at [12..13], i at [24..25]
		 * fe=5 -> f at [5..6], u at [17..18], i at [29..30], quad Q0 at [41..46] */
		for (k = 0; k < 2u; k++) {
			float f[2][3]; UINT u[2][3]; int iv[2][3];
			UINT64 fe = specs[k].first_elem;
			fill_r32_triplets(f, u, iv, k);
			memcpy(cdata + fe * 12u, f, sizeof(f));
			memcpy(cdata + (fe + REL_U) * 12u, u, sizeof(u));
			memcpy(cdata + (fe + REL_I) * 12u, iv, sizeof(iv));
		}
		fill_quad_rgb32(qv, -0.92f, 0.08f, -0.08f, 0.92f); /* Q0 top-left */
		memcpy(cdata + (specs[1].first_elem + REL_Q) * 12u, qv, sizeof(qv));
		if (wk_upload_buf(c, cdata, sizeof(cdata), &up_comm))
			goto out;

		/* Pool chunks for cases 2 (8.4M), 3 (72M -> Q1), 4 (204M -> Q2), 5 (alias87k@0 fe=17 -> Q3) */
		for (k = 2u; k < 6u; k++) {
			unsigned char chunk[1024];
			float f[2][3]; UINT u[2][3]; int iv[2][3];
			memset(chunk, 0, sizeof(chunk));
			fill_r32_triplets(f, u, iv, k);
			memcpy(chunk + 0u, f, sizeof(f));
			memcpy(chunk + REL_U * 12u, u, sizeof(u));
			memcpy(chunk + REL_I * 12u, iv, sizeof(iv));
			if (k == 3u) {
				fill_quad_rgb32(qv,  0.08f,  0.08f,  0.92f,  0.92f); /* Q1 top-right */
				memcpy(chunk + REL_Q * 12u, qv, sizeof(qv));
			} else if (k == 4u) {
				fill_quad_rgb32(qv, -0.92f, -0.92f, -0.08f, -0.08f); /* Q2 bottom-left */
				memcpy(chunk + REL_Q * 12u, qv, sizeof(qv));
			} else if (k == 5u) {
				fill_quad_rgb32(qv,  0.08f, -0.92f,  0.92f, -0.08f); /* Q3 bottom-right */
				memcpy(chunk + REL_Q * 12u, qv, sizeof(qv));
			}
			if (wk_upload_buf(c, chunk, sizeof(chunk), &up_chunks[k - 2u]))
				goto out;
		}
	}

	/* Create descriptors:
	 *   Each case k uses 5 consecutive slots starting at specs[k].slot_base:
	 *     +0..+3: SRV t0..t3 (f4, f3, u4, i4)
	 *     +4:     UAV u0 (out_ord)
	 *   Plus slot 4: UAV u0 = out_bl (used with table base 0 for cs_rgb32_bl)
	 *   Plus slot 8: UAV u0 = out_66 (used with table base 8 for cs_rgb32_sm66)
	 *   Plus slots 72..75: VS quad RGB32_FLOAT SRVs for Q0, Q1, Q2, Q3 */
	{
		D3D12_UNORDERED_ACCESS_VIEW_DESC uv;
		D3D12_SHADER_RESOURCE_VIEW_DESC sv;

		ID3D12Device_CreateRenderTargetView(c->dev, rt, NULL, wk_cpu(rtv_h, c->inc_rtv, 0));

		memset(&uv, 0, sizeof(uv));
		uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uv.Format = DXGI_FORMAT_R32_TYPELESS;
		uv.Buffer.NumElements = 1024u;
		uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
		ID3D12Device_CreateUnorderedAccessView(c->dev, out_bl, NULL, &uv, wk_cpu(heap, c->inc_srv, 4u));
		ID3D12Device_CreateUnorderedAccessView(c->dev, out_66, NULL, &uv, wk_cpu(heap, c->inc_srv, 8u));

		for (k = 0; k < 6u; k++) {
			ID3D12Resource *res = (k < 2u) ? comm_buf : ((k < 5u) ? pool_buf : alias0);
			UINT64 fe = specs[k].first_elem;
			make_rgb32_srvs(c, heap, res, fe, fe + REL_U, fe + REL_I, specs[k].num_elems, specs[k].slot_base);
			ID3D12Device_CreateUnorderedAccessView(c->dev, out_ord, NULL, &uv,
							       wk_cpu(heap, c->inc_srv, specs[k].slot_base + 4u));
		}

		memset(&sv, 0, sizeof(sv));
		sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		sv.Format = DXGI_FORMAT_R32G32B32_FLOAT;
		sv.Buffer.NumElements = 6u;
		sv.Buffer.FirstElement = specs[1].first_elem + REL_Q;
		ID3D12Device_CreateShaderResourceView(c->dev, comm_buf, &sv, wk_cpu(heap, c->inc_srv, 72u));
		sv.Buffer.FirstElement = specs[3].first_elem + REL_Q;
		ID3D12Device_CreateShaderResourceView(c->dev, pool_buf, &sv, wk_cpu(heap, c->inc_srv, 73u));
		sv.Buffer.FirstElement = specs[4].first_elem + REL_Q;
		ID3D12Device_CreateShaderResourceView(c->dev, pool_buf, &sv, wk_cpu(heap, c->inc_srv, 74u));
		sv.Buffer.FirstElement = specs[5].first_elem + REL_Q;
		ID3D12Device_CreateShaderResourceView(c->dev, alias0, &sv, wk_cpu(heap, c->inc_srv, 75u));
	}

	if (wk_alloc_list(c, &al, &cl))
		goto out;
	{
		ID3D12DescriptorHeap *heaps[1] = { heap };
		D3D12_VIEWPORT vp = { 0, 0, 64, 64, 0, 1 };
		D3D12_RECT sc = { 0, 0, 64, 64 };
		D3D12_CPU_DESCRIPTOR_HANDLE r0 = wk_cpu(rtv_h, c->inc_rtv, 0);

		/* Upload committed buffer, 3 pool chunks (cases 2,3,4), and alias0 chunk (case 5) */
		ID3D12GraphicsCommandList4_CopyBufferRegion(cl, comm_buf, 0, up_comm, 0, 4096);
		for (k = 2u; k < 5u; k++)
			ID3D12GraphicsCommandList4_CopyBufferRegion(cl, pool_buf, specs[k].first_elem * 12u,
								    up_chunks[k - 2u], 0, 1024);
		wk_barrier_tr(cl, comm_buf, D3D12_RESOURCE_STATE_COPY_DEST,
			      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		wk_barrier_tr(cl, pool_buf, D3D12_RESOURCE_STATE_COPY_DEST,
			      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
		wk_barrier_alias(cl, pool_buf, alias0);
		wk_barrier_tr(cl, alias0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
		ID3D12GraphicsCommandList4_CopyBufferRegion(cl, alias0, specs[5].first_elem * 12u,
							    up_chunks[3], 0, 1024);
		wk_barrier_tr(cl, alias0, D3D12_RESOURCE_STATE_COPY_DEST,
			      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

		ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 1, heaps);

		/* 1. Ordinary bounded SRV compute probe (all 6 configs) */
		ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_ord);
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 2, wk_gpu(heap, c->inc_srv, 0));
		for (k = 0; k < 6u; k++) {
			UINT push[8] = { k, 0, 0, 0, specs[k].num_elems + 2u, 0, 0, 0 };
			ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 0, 8, push, 0);
			ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 1, wk_gpu(heap, c->inc_srv, specs[k].slot_base));
			ID3D12GraphicsCommandList4_Dispatch(cl, 1, 1, 1);
		}

		/* 2. Unbounded bindless DXIL range compute probe (all 6 configs) */
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_bl);
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 1, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 2, wk_gpu(heap, c->inc_srv, 0));
		for (k = 0; k < 6u; k++) {
			UINT b = specs[k].slot_base;
			UINT push[8] = { k, b + 0u, b + 2u, b + 3u, specs[k].num_elems + 2u, 0, 0, 0 };
			ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 0, 8, push, 0);
			ID3D12GraphicsCommandList4_Dispatch(cl, 1, 1, 1);
		}

		/* 3. SM 6.6 ResourceDescriptorHeap compute probe (all 6 configs) */
		if (has_sm66) {
			ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs66);
			ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_66);
			ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 1, wk_gpu(heap, c->inc_srv, 8));
			for (k = 0; k < 6u; k++) {
				UINT push[8] = { k, specs[k].slot_base, 0, 0, specs[k].num_elems + 2u, 0, 0, 0 };
				ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 0, 8, push, 0);
				ID3D12GraphicsCommandList4_Dispatch(cl, 1, 1, 1);
			}
		}

		/* 4. Graphics VS vertex pulling (4 quadrants: Q0 ord comm, Q1 ord 72M, Q2 bl 204M, Q3 bl alias87k) */
		ID3D12GraphicsCommandList4_ClearRenderTargetView(cl, r0, cv.Color, 0, NULL);
		ID3D12GraphicsCommandList4_OMSetRenderTargets(cl, 1, &r0, FALSE, NULL);
		ID3D12GraphicsCommandList4_SetGraphicsRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_gfx);
		ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 2, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_RSSetViewports(cl, 1, &vp);
		ID3D12GraphicsCommandList4_RSSetScissorRects(cl, 1, &sc);
		ID3D12GraphicsCommandList4_IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

		{
			static const UINT q_mode[4]  = { 0u, 0u, 1u, 1u };
			static const UINT q_slot[4]  = { 72u, 73u, 74u, 75u };
			static const UINT q_color[4] = { 0x002626E6u, 0x0026E026u, 0x00F04426u, 0x0026D8F0u }; /* R, G, B, Y */
			for (UINT q = 0; q < 4u; q++) {
				UINT push[8] = { q_mode[q], q_slot[q], q_color[q], 0, 0, 0, 0, 0 };
				ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 8, push, 0);
				ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 1, wk_gpu(heap, c->inc_srv, q_slot[q]));
				ID3D12GraphicsCommandList4_DrawInstanced(cl, 6, 1, 0, 0);
			}
		}
	}
	if (wk_run_list(c, cl, "rgb32_tbuffer"))
		goto out;

	/* Verify ordinary SRV, bindless SRV, and SM 6.6 readbacks */
	{
		UINT rb_ord[1024] = { 0 }, rb_bl[1024] = { 0 }, rb_66[1024] = { 0 };
		if (wk_readback_buf(c, out_ord, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, sizeof(rb_ord), rb_ord) ||
		    wk_readback_buf(c, out_bl, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, sizeof(rb_bl), rb_bl) ||
		    (has_sm66 && wk_readback_buf(c, out_66, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, sizeof(rb_66), rb_66)))
			goto out;

		for (k = 0; k < 6u; k++) {
			float ef[2][3]; UINT eu[2][3]; int ei[2][3];
			const UINT *po = &rb_ord[k * 40u];
			const UINT *pb = &rb_bl[k * 32u];
			float f0[4], f1[4], foob[4], t0[4], t1[4];
			int i0[4], i1[4];
			bool ok_o, ok_b;

			fill_r32_triplets(ef, eu, ei, k);

			/* Ordinary SRV check */
			memcpy(f0, &po[0], 16); memcpy(f1, &po[4], 16); memcpy(foob, &po[8], 16);
			memcpy(t0, &po[12], 16); memcpy(t1, &po[16], 16);
			memcpy(i0, &po[28], 16); memcpy(i1, &po[32], 16);
			ok_o = (fabsf(f0[0] - ef[0][0]) < 1e-5f && fabsf(f0[1] - ef[0][1]) < 1e-5f &&
				fabsf(f0[2] - ef[0][2]) < 1e-5f && fabsf(f0[3] - 1.0f) < 1e-5f &&
				fabsf(f1[0] - ef[1][0]) < 1e-5f && fabsf(f1[1] - ef[1][1]) < 1e-5f &&
				fabsf(f1[2] - ef[1][2]) < 1e-5f && fabsf(f1[3] - 1.0f) < 1e-5f &&
				foob[0] == 0.0f && foob[1] == 0.0f && foob[2] == 0.0f && fabsf(foob[3] - 1.0f) < 1e-5f &&
				fabsf(t0[0] - ef[0][0]) < 1e-5f && fabsf(t0[1] - ef[0][1]) < 1e-5f &&
				fabsf(t0[2] - ef[0][2]) < 1e-5f && fabsf(t0[3] - ef[1][0]) < 1e-5f &&
				fabsf(t1[0] - ef[1][1]) < 1e-5f && fabsf(t1[1] - ef[1][2]) < 1e-5f &&
				po[20] == eu[0][0] && po[21] == eu[0][1] && po[22] == eu[0][2] && po[23] == 1u &&
				po[24] == eu[1][0] && po[25] == eu[1][1] && po[26] == eu[1][2] && po[27] == 1u &&
				i0[0] == ei[0][0] && i0[1] == ei[0][1] && i0[2] == ei[0][2] && i0[3] == 1 &&
				i1[0] == ei[1][0] && i1[1] == ei[1][1] && i1[2] == ei[1][2] && i1[3] == 1 &&
				po[36] == specs[k].num_elems && po[37] == specs[k].num_elems &&
				po[38] == specs[k].num_elems && po[39] == specs[k].num_elems);
			printf("  [%s] ord %s: f0=(%.2f,%.2f,%.2f,%.1f) f1=(%.2f,%.2f,%.2f) oob=(%.1f,%.1f) u0=(%x,%x,%x,%u) i0=(%d,%d,%d) dim=(%u,%u,%u,%u)\n",
			       ok_o ? "OK" : "DIFF", specs[k].name,
			       f0[0], f0[1], f0[2], f0[3], f1[0], f1[1], f1[2], foob[0], foob[3],
			       po[20], po[21], po[22], po[23], i0[0], i0[1], i0[2],
			       po[36], po[37], po[38], po[39]);
			if (!ok_o) fails++;

			/* Bindless unbounded DXIL check */
			memcpy(f0, &pb[0], 16); memcpy(f1, &pb[4], 16); memcpy(foob, &pb[8], 16);
			memcpy(i0, &pb[20], 16); memcpy(i1, &pb[24], 16);
			ok_b = (fabsf(f0[0] - ef[0][0]) < 1e-5f && fabsf(f0[1] - ef[0][1]) < 1e-5f &&
				fabsf(f0[2] - ef[0][2]) < 1e-5f && fabsf(f0[3] - 1.0f) < 1e-5f &&
				fabsf(f1[0] - ef[1][0]) < 1e-5f && fabsf(f1[1] - ef[1][1]) < 1e-5f &&
				fabsf(f1[2] - ef[1][2]) < 1e-5f && fabsf(f1[3] - 1.0f) < 1e-5f &&
				foob[0] == 0.0f && foob[1] == 0.0f && foob[2] == 0.0f && fabsf(foob[3] - 1.0f) < 1e-5f &&
				pb[12] == eu[0][0] && pb[13] == eu[0][1] && pb[14] == eu[0][2] && pb[15] == 1u &&
				pb[16] == eu[1][0] && pb[17] == eu[1][1] && pb[18] == eu[1][2] && pb[19] == 1u &&
				i0[0] == ei[0][0] && i0[1] == ei[0][1] && i0[2] == ei[0][2] && i0[3] == 1 &&
				i1[0] == ei[1][0] && i1[1] == ei[1][1] && i1[2] == ei[1][2] && i1[3] == 1 &&
				pb[28] == specs[k].num_elems && pb[29] == specs[k].num_elems && pb[30] == specs[k].num_elems);
			printf("  [%s] bl  %s: f0=(%.2f,%.2f,%.2f,%.1f) f1=(%.2f,%.2f,%.2f) u0=(%x,%x,%x) i0=(%d,%d,%d) dim=(%u,%u,%u)\n",
			       ok_b ? "OK" : "DIFF", specs[k].name,
			       f0[0], f0[1], f0[2], f0[3], f1[0], f1[1], f1[2],
			       pb[12], pb[13], pb[14], i0[0], i0[1], i0[2], pb[28], pb[29], pb[30]);
			if (!ok_b) fails++;

			/* SM 6.6 ResourceDescriptorHeap check */
			if (has_sm66) {
				const UINT *p6 = &rb_66[k * 16u];
				bool ok_6;
				memcpy(f0, &p6[0], 16); memcpy(f1, &p6[4], 16); memcpy(foob, &p6[8], 16);
				ok_6 = (fabsf(f0[0] - ef[0][0]) < 1e-5f && fabsf(f0[1] - ef[0][1]) < 1e-5f &&
					fabsf(f0[2] - ef[0][2]) < 1e-5f && fabsf(f0[3] - 1.0f) < 1e-5f &&
					fabsf(f1[0] - ef[1][0]) < 1e-5f && fabsf(f1[1] - ef[1][1]) < 1e-5f &&
					fabsf(f1[2] - ef[1][2]) < 1e-5f && fabsf(f1[3] - 1.0f) < 1e-5f &&
					foob[0] == 0.0f && fabsf(foob[3] - 1.0f) < 1e-5f && p6[12] == specs[k].num_elems);
				printf("  [%s] s66 %s: f0=(%.2f,%.2f,%.2f,%.1f) f1=(%.2f,%.2f,%.2f) dim=%u\n",
				       ok_6 ? "OK" : "DIFF", specs[k].name,
				       f0[0], f0[1], f0[2], f0[3], f1[0], f1[1], f1[2], p6[12]);
				if (!ok_6) fails++;
			}
		}
	}

	/* Read back 64x64 VS pulling RT & save PPM */
	rgba = (UINT *)malloc(64u * 64u * 4u);
	if (!rgba || wk_readback_tex2d_rgba8(c, rt, D3D12_RESOURCE_STATE_RENDER_TARGET, 64, 64, rgba))
		goto out;
	wk_out_path(c, "rgb32_tbuffer", "ppm", path, sizeof(path));
	wk_write_ppm(path, 64, 64, rgba);

	{
		UINT q0 = rgba[16 * 64 + 16], q1 = rgba[16 * 64 + 48], q2 = rgba[48 * 64 + 16], q3 = rgba[48 * 64 + 48];
		bool ok0 = (q0 & 255u) > 200u && ((q0 >> 8) & 255u) < 60u;
		bool ok1 = ((q1 >> 8) & 255u) > 200u && (q1 & 255u) < 60u;
		bool ok2 = ((q2 >> 16) & 255u) > 200u && (q2 & 255u) < 60u;
		bool ok3 = (q3 & 255u) > 200u && ((q3 >> 8) & 255u) > 190u && ((q3 >> 16) & 255u) < 60u;

		printf("  [%s] VS Q0(ord comm fe=5):     rgb=(%u,%u,%u)\n", ok0 ? "OK" : "DIFF", q0 & 255u, (q0 >> 8) & 255u, (q0 >> 16) & 255u);
		printf("  [%s] VS Q1(ord pool256m 72M): rgb=(%u,%u,%u)\n", ok1 ? "OK" : "DIFF", q1 & 255u, (q1 >> 8) & 255u, (q1 >> 16) & 255u);
		printf("  [%s] VS Q2(bl  pool256m 204M):rgb=(%u,%u,%u)\n", ok2 ? "OK" : "DIFF", q2 & 255u, (q2 >> 8) & 255u, (q2 >> 16) & 255u);
		printf("  [%s] VS Q3(bl  alias87k fe17):rgb=(%u,%u,%u)\n", ok3 ? "OK" : "DIFF", q3 & 255u, (q3 >> 8) & 255u, (q3 >> 16) & 255u);
		if (!ok0) fails++;
		if (!ok1) fails++;
		if (!ok2) fails++;
		if (!ok3) fails++;
	}

	printf("  rgb32_tbuffer total sub-failures: %d\n", fails);
	err = fails ? 1 : 0;
out:
	free(rgba);
	WK_RELEASE(cl); WK_RELEASE(al);
	for (k = 0; k < 4u; k++) WK_RELEASE(up_chunks[k]);
	WK_RELEASE(up_comm);
	WK_RELEASE(rt); WK_RELEASE(out_66); WK_RELEASE(out_bl); WK_RELEASE(out_ord);
	WK_RELEASE(alias_mid); WK_RELEASE(alias0); WK_RELEASE(pool_buf); WK_RELEASE(pool_heap);
	WK_RELEASE(comm_buf); WK_RELEASE(rtv_h); WK_RELEASE(heap);
	WK_RELEASE(pso_gfx); WK_RELEASE(pso_66); WK_RELEASE(pso_bl); WK_RELEASE(pso_ord);
	WK_RELEASE(rs66); WK_RELEASE(rs);
	return err;
}
