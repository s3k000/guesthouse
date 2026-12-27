// SPDX-License-Identifier: MIT
// Cases bindless_pull, indirect_count, append_counter, and root_pack for d3d12wicked.

#include "d3d12wicked.h"
#include "wicked/wicked_shaders.h"

struct xform_row {
	float r0[4];
	float r1[4];
};

static int make_pull_pso(struct wk_ctx *c, ID3D12RootSignature *rs, ID3D12PipelineState **out)
{
	D3D12_GRAPHICS_PIPELINE_STATE_DESC gd;

	memset(&gd, 0, sizeof(gd));
	gd.pRootSignature = rs;
	gd.VS.pShaderBytecode = wk_vs_pull;
	gd.VS.BytecodeLength = sizeof(wk_vs_pull);
	gd.PS.pShaderBytecode = wk_ps_pull;
	gd.PS.BytecodeLength = sizeof(wk_ps_pull);
	gd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	gd.SampleMask = UINT_MAX;
	gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	gd.NumRenderTargets = 1;
	gd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	gd.SampleDesc.Count = 1;
	WK_CHECK("pull gfx PSO", ID3D12Device_CreateGraphicsPipelineState(c->dev, &gd, &IID_ID3D12PipelineState, (void **)out));
	return 0;
}

static void create_dummy_samplers(struct wk_ctx *c, ID3D12DescriptorHeap *smp)
{
	D3D12_SAMPLER_DESC sd;
	UINT i;

	memset(&sd, 0, sizeof(sd));
	sd.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	sd.MaxLOD = D3D12_FLOAT32_MAX;
	for (i = 0; i < 8; i++)
		ID3D12Device_CreateSampler(c->dev, &sd, wk_cpu(smp, c->inc_smp, i));
}

int wk_case_bindless_pull(struct wk_ctx *c)
{
	/* 64 MiB suballocated buffer with large nonzero FirstElement & StartIndexLocation */
	const UINT64 POOL_SZ  = 64ull * 1024ull * 1024ull;
	const UINT64 OFF_HI   = 36ull * 1024ull * 1024ull;
	const UINT64 O_RAW    = 0u;
	const UINT64 O_REORD  = 4096u;
	const UINT64 O_VBF4   = 8192u;
	const UINT64 O_VBU16  = 16384u;
	const UINT64 O_META   = 24576u;
	const UINT64 O_XFORM  = 32768u;
	const UINT64 O_IB     = 40960u;
	const UINT64 CHUNK_SZ = 49152u;

	ID3D12RootSignature *rs = NULL;
	ID3D12PipelineState *pso = NULL;
	ID3D12CommandSignature *csig = NULL;
	ID3D12DescriptorHeap *heap = NULL, *smp = NULL, *rtv_heap = NULL;
	ID3D12Resource *pool = NULL, *up_chunk = NULL, *rt = NULL;
	ID3D12Resource *cb0 = NULL, *cb1 = NULL, *cb2 = NULL, *ind_buf = NULL;
	ID3D12CommandAllocator *al = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	unsigned char *chunk = NULL;
	UINT *rgba = NULL;
	char path[MAX_PATH];
	int err = 1;

	/* Prepare identical data layout in both offset 0 and offset 36 MiB */
	static const uint32_t raw_insts[8] = { 0, 1, 2, 3, 0, 1, 2, 3 };
	static const uint32_t reorder[4] = { 2, 3, 0, 1 };
	static const float vb_f4[4][4] = {
		{ -0.40f, -0.40f, 0.0f, 1.0f },
		{  0.40f, -0.40f, 0.0f, 1.0f },
		{ -0.40f,  0.40f, 0.0f, 1.0f },
		{  0.40f,  0.40f, 0.0f, 1.0f },
	};
	/* UNORM16 mapped [0,1] -> [-1,1], stored in reordered order so reorder[vid] recovers quad */
	static const uint16_t vb_u16[4][4] = {
		{ 19661, 45875, 32768, 65535 }, /* (-0.4, +0.4) */
		{ 45875, 45875, 32768, 65535 }, /* (+0.4, +0.4) */
		{ 19661, 19661, 32768, 65535 }, /* (-0.4, -0.4) */
		{ 45875, 19661, 32768, 65535 }, /* (+0.4, -0.4) */
	};
	static const uint32_t meta[4][4] = {
		{ 230,  40,  40, 255 }, /* Q0: red */
		{  40, 230,  40, 255 }, /* Q1: green */
		{  40,  80, 240, 255 }, /* Q2: blue */
		{ 240, 220,  40, 255 }, /* Q3: yellow */
	};
	static const struct xform_row xfs[4] = {
		{ { 1, 0, 0, -0.50f }, { 0, 1, 0,  0.50f } }, /* Q0 top-left */
		{ { 1, 0, 0,  0.50f }, { 0, 1, 0,  0.50f } }, /* Q1 top-right */
		{ { 1, 0, 0, -0.50f }, { 0, 1, 0, -0.50f } }, /* Q2 bot-left */
		{ { 1, 0, 0,  0.50f }, { 0, 1, 0, -0.50f } }, /* Q3 bot-right */
	};
	static const uint32_t ib[6] = { 0, 1, 2, 2, 1, 3 };
	static const float cb0_data[8] = { 0.0f, 0.0f, 0.0f, 0.0f, 0, 0, 0, 0 };
	static const float cb1_data[8] = { 1.0f, 1.0f, 1.0f, 1.0f, 0, 0, 0, 0 };
	static const float cb2_data[8] = { 1.0f, 1.0f, 1.0f, 1.0f, 0, 0, 0, 0 };
	struct { UINT rc0; D3D12_DRAW_INDEXED_ARGUMENTS draw; } ind_cmd;

	if (wk_make_rs_from_blob(c, wk_vs_pull, sizeof(wk_vs_pull), &rs) ||
	    make_pull_pso(c, rs, &pso) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 128, TRUE, &heap) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 16, TRUE, &smp) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4, FALSE, &rtv_heap))
		goto out;
	create_dummy_samplers(c, smp);

	/* Indirect command signature: 1 root constant (param 0, dest offset 0 = b999.p_d0) + DrawIndexed */
	{
		D3D12_INDIRECT_ARGUMENT_DESC args[2];
		D3D12_COMMAND_SIGNATURE_DESC csd;

		memset(args, 0, sizeof(args));
		args[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
		args[0].Constant.RootParameterIndex = 0;
		args[0].Constant.DestOffsetIn32BitValues = 0;
		args[0].Constant.Num32BitValuesToSet = 1;
		args[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
		memset(&csd, 0, sizeof(csd));
		csd.ByteStride = sizeof(ind_cmd);
		csd.NumArgumentDescs = 2;
		csd.pArgumentDescs = args;
		WK_CHECK("CreateCommandSignature pull",
			 ID3D12Device_CreateCommandSignature(c->dev, &csd, rs, &IID_ID3D12CommandSignature, (void **)&csig));
	}

	chunk = (unsigned char *)calloc(1, CHUNK_SZ);
	if (!chunk) goto out;
	memcpy(chunk + O_RAW,   raw_insts, sizeof(raw_insts));
	memcpy(chunk + O_REORD, reorder,   sizeof(reorder));
	memcpy(chunk + O_VBF4,  vb_f4,     sizeof(vb_f4));
	memcpy(chunk + O_VBU16, vb_u16,    sizeof(vb_u16));
	memcpy(chunk + O_META,  meta,      sizeof(meta));
	memcpy(chunk + O_XFORM, xfs,       sizeof(xfs));
	memcpy(chunk + O_IB,    ib,        sizeof(ib));

	memset(&ind_cmd, 0, sizeof(ind_cmd));
	ind_cmd.rc0 = 12u; /* byte offset of raw_insts[3] = 3 -> Q3 yellow! */
	ind_cmd.draw.IndexCountPerInstance = 6;
	ind_cmd.draw.InstanceCount = 1;
	ind_cmd.draw.StartIndexLocation = (UINT)((OFF_HI + O_IB) / 4u);
	ind_cmd.draw.BaseVertexLocation = 0;
	ind_cmd.draw.StartInstanceLocation = 0;

	if (wk_buf(c, &wk_def_heap, POOL_SZ, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &pool) ||
	    wk_upload_buf(c, chunk, CHUNK_SZ, &up_chunk) ||
	    wk_upload_buf(c, cb0_data, 256, &cb0) ||
	    wk_upload_buf(c, cb1_data, 256, &cb1) ||
	    wk_upload_buf(c, cb2_data, 256, &cb2) ||
	    wk_upload_buf(c, &ind_cmd, sizeof(ind_cmd), &ind_buf) ||
	    wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM,
		     D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, NULL, &rt))
		goto out;
	ID3D12Device_CreateRenderTargetView(c->dev, rt, NULL, wk_cpu(rtv_heap, c->inc_rtv, 0));

	/* Create bindless SRVs at slots 50..55 (offset 0) and 60..65 (offset 36 MiB!) */
	{
		int pass;

		for (pass = 0; pass < 2; pass++) {
			UINT64 base = pass ? OFF_HI : 0ull;
			UINT slot = pass ? 60u : 50u;
			D3D12_SHADER_RESOURCE_VIEW_DESC sv;

			/* +0: raw ByteAddressBuffer (space2) */
			memset(&sv, 0, sizeof(sv));
			sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			sv.Format = DXGI_FORMAT_R32_TYPELESS;
			sv.Buffer.FirstElement = (UINT)((base + O_RAW) / 4u);
			sv.Buffer.NumElements = 8;
			sv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
			ID3D12Device_CreateShaderResourceView(c->dev, pool, &sv, wk_cpu(heap, c->inc_srv, slot + 0));

			/* +1: Buffer<uint> ib_reorder (space3) */
			memset(&sv, 0, sizeof(sv));
			sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			sv.Format = DXGI_FORMAT_R32_UINT;
			sv.Buffer.FirstElement = (UINT)((base + O_REORD) / 4u);
			sv.Buffer.NumElements = 4;
			ID3D12Device_CreateShaderResourceView(c->dev, pool, &sv, wk_cpu(heap, c->inc_srv, slot + 1));

			/* +2: Buffer<float4> vb_pos_f4 (space4) */
			sv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
			sv.Buffer.FirstElement = (UINT)((base + O_VBF4) / 16u);
			sv.Buffer.NumElements = 4;
			ID3D12Device_CreateShaderResourceView(c->dev, pool, &sv, wk_cpu(heap, c->inc_srv, slot + 2));

			/* +3: Buffer<float4> R16G16B16A16_UNORM (space5) */
			sv.Format = DXGI_FORMAT_R16G16B16A16_UNORM;
			sv.Buffer.FirstElement = (UINT)((base + O_VBU16) / 8u);
			sv.Buffer.NumElements = 4;
			ID3D12Device_CreateShaderResourceView(c->dev, pool, &sv, wk_cpu(heap, c->inc_srv, slot + 3));

			/* +4: Buffer<uint4> meta (space6) */
			sv.Format = DXGI_FORMAT_R32G32B32A32_UINT;
			sv.Buffer.FirstElement = (UINT)((base + O_META) / 16u);
			sv.Buffer.NumElements = 4;
			ID3D12Device_CreateShaderResourceView(c->dev, pool, &sv, wk_cpu(heap, c->inc_srv, slot + 4));

			/* +5: StructuredBuffer<XformRow> (space7) */
			sv.Format = DXGI_FORMAT_UNKNOWN;
			sv.Buffer.FirstElement = (UINT)((base + O_XFORM) / sizeof(struct xform_row));
			sv.Buffer.NumElements = 4;
			sv.Buffer.StructureByteStride = sizeof(struct xform_row);
			ID3D12Device_CreateShaderResourceView(c->dev, pool, &sv, wk_cpu(heap, c->inc_srv, slot + 5));
		}
	}

	if (wk_alloc_list(c, &al, &cl)) goto out;
	ID3D12GraphicsCommandList4_CopyBufferRegion(cl, pool, 0, up_chunk, 0, CHUNK_SZ);
	ID3D12GraphicsCommandList4_CopyBufferRegion(cl, pool, OFF_HI, up_chunk, 0, CHUNK_SZ);
	wk_barrier_tr(cl, pool, D3D12_RESOURCE_STATE_COPY_DEST,
		      D3D12_RESOURCE_STATE_GENERIC_READ);

	{
		ID3D12DescriptorHeap *heaps[2] = { heap, smp };
		D3D12_VIEWPORT vp = { 0, 0, 64, 64, 0, 1 };
		D3D12_RECT sc = { 0, 0, 64, 64 };
		D3D12_CPU_DESCRIPTOR_HANDLE rtv = wk_cpu(rtv_heap, c->inc_rtv, 0);
		float clear[4] = { 0.05f, 0.05f, 0.05f, 1.0f };
		D3D12_INDEX_BUFFER_VIEW ibv;
		UINT push[12];

		ID3D12GraphicsCommandList4_ClearRenderTargetView(cl, rtv, clear, 0, NULL);
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso);
		ID3D12GraphicsCommandList4_SetGraphicsRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 2, heaps);
		ID3D12GraphicsCommandList4_SetGraphicsRootConstantBufferView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(cb0));
		ID3D12GraphicsCommandList4_SetGraphicsRootConstantBufferView(cl, 2, ID3D12Resource_GetGPUVirtualAddress(cb1));
		ID3D12GraphicsCommandList4_SetGraphicsRootConstantBufferView(cl, 3, ID3D12Resource_GetGPUVirtualAddress(cb2));
		ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 4, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 5, wk_gpu(smp, c->inc_smp, 0));
		ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 6, wk_gpu(smp, c->inc_smp, 0));
		ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 7, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_RSSetViewports(cl, 1, &vp);
		ID3D12GraphicsCommandList4_RSSetScissorRects(cl, 1, &sc);
		ID3D12GraphicsCommandList4_OMSetRenderTargets(cl, 1, &rtv, FALSE, NULL);
		ID3D12GraphicsCommandList4_IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

		ibv.BufferLocation = ID3D12Resource_GetGPUVirtualAddress(pool);
		ibv.SizeInBytes = (UINT)POOL_SZ;
		ibv.Format = DXGI_FORMAT_R32_UINT;
		ID3D12GraphicsCommandList4_IASetIndexBuffer(cl, &ibv);

		/* Q0 (top-left, RED): offset 0, FirstElement=0, StartIndexLocation=O_IB/4 */
		memset(push, 0, sizeof(push));
		push[0] = 0u; push[1] = 50; push[2] = 51; push[3] = 52; push[4] = 53; push[5] = 54; push[6] = 55; push[7] = 0u;
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 12, push, 0);
		ID3D12GraphicsCommandList4_DrawIndexedInstanced(cl, 6, 1, (UINT)(O_IB / 4u), 0, 0);

		/* Q1 (top-right, GREEN): offset 36 MiB, large FirstElement + large StartIndexLocation */
		push[0] = 4u; push[1] = 60; push[2] = 61; push[3] = 62; push[4] = 63; push[5] = 64; push[6] = 65; push[7] = 0u;
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 12, push, 0);
		ID3D12GraphicsCommandList4_DrawIndexedInstanced(cl, 6, 1, (UINT)((OFF_HI + O_IB) / 4u), 0, 0);

		/* Q2 (bot-left, BLUE): offset 36 MiB + ib_reorder Buffer<uint> + R16G16B16A16_UNORM Buffer<float4> */
		push[0] = 8u; push[7] = 3u; /* bit0=reorder, bit1=UNORM16 */
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 12, push, 0);
		ID3D12GraphicsCommandList4_DrawIndexedInstanced(cl, 6, 1, (UINT)((OFF_HI + O_IB) / 4u), 0, 0);

		/* Q3 (bot-right, YELLOW): offset 36 MiB + ExecuteIndirect(CONSTANT + DRAW_INDEXED) */
		push[0] = 0u; push[7] = 3u;
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 12, push, 0);
		ID3D12GraphicsCommandList4_ExecuteIndirect(cl, csig, 1, ind_buf, 0, NULL, 0);
	}
	if (wk_run_list(c, cl, "bindless_pull")) goto out;

	rgba = (UINT *)malloc(64u * 64u * 4u);
	if (!rgba || wk_readback_tex2d_rgba8(c, rt, D3D12_RESOURCE_STATE_RENDER_TARGET, 64, 64, rgba))
		goto out;
	wk_out_path(c, "bindless_pull", "ppm", path, sizeof(path));
	wk_write_ppm(path, 64, 64, rgba);
	{
		UINT q0 = rgba[16 * 64 + 16];
		UINT q1 = rgba[16 * 64 + 48];
		UINT q2 = rgba[48 * 64 + 16];
		UINT q3 = rgba[48 * 64 + 48];
		bool ok0 = (q0 & 255) > 200 && ((q0 >> 8) & 255) < 60;
		bool ok1 = ((q1 >> 8) & 255) > 200 && (q1 & 255) < 60;
		bool ok2 = ((q2 >> 16) & 255) > 200 && (q2 & 255) < 60;
		bool ok3 = (q3 & 255) > 200 && ((q3 >> 8) & 255) > 190 && ((q3 >> 16) & 255) < 60;

		printf("  Q0(off0/f4)=(%u,%u,%u) Q1(36MB/f4)=(%u,%u,%u) Q2(36MB/u16+reord)=(%u,%u,%u) Q3(36MB/ind+rc)=(%u,%u,%u)\n",
		       q0 & 255, (q0 >> 8) & 255, (q0 >> 16) & 255,
		       q1 & 255, (q1 >> 8) & 255, (q1 >> 16) & 255,
		       q2 & 255, (q2 >> 8) & 255, (q2 >> 16) & 255,
		       q3 & 255, (q3 >> 8) & 255, (q3 >> 16) & 255);
		if (!ok0 || !ok1 || !ok2 || !ok3)
			goto out;
	}
	err = 0;
out:
	free(rgba); free(chunk);
	WK_RELEASE(cl); WK_RELEASE(al);
	WK_RELEASE(ind_buf); WK_RELEASE(cb2); WK_RELEASE(cb1); WK_RELEASE(cb0);
	WK_RELEASE(rt); WK_RELEASE(up_chunk); WK_RELEASE(pool);
	WK_RELEASE(rtv_heap); WK_RELEASE(smp); WK_RELEASE(heap);
	WK_RELEASE(csig); WK_RELEASE(pso); WK_RELEASE(rs);
	return err;
}

int wk_case_indirect_count(struct wk_ctx *c)
{
	ID3D12RootSignature *rs = NULL;
	ID3D12PipelineState *pso_gfx = NULL, *pso_gen = NULL, *pso_wrk = NULL;
	ID3D12CommandSignature *sig_di = NULL, *sig_cdi = NULL, *sig_disp = NULL;
	ID3D12DescriptorHeap *heap = NULL, *smp = NULL, *rtv_heap = NULL;
	ID3D12Resource *args_buf = NULL, *wrk_buf = NULL, *rt = NULL;
	ID3D12Resource *b_raw = NULL, *b_vb = NULL, *b_meta = NULL, *b_xf = NULL, *b_ib = NULL;
	ID3D12Resource *cb0 = NULL, *cb1 = NULL, *cb2 = NULL;
	ID3D12CommandAllocator *al = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	UINT *rgba = NULL;
	uint32_t wrk_out[128];
	char path[MAX_PATH];
	int err = 1;

	static const uint32_t raw_insts[5] = { 0, 1, 2, 3, 4 };
	static const float vb_f4[4][4] = {
		{ -0.40f, -0.40f, 0.0f, 1.0f }, {  0.40f, -0.40f, 0.0f, 1.0f },
		{ -0.40f,  0.40f, 0.0f, 1.0f }, {  0.40f,  0.40f, 0.0f, 1.0f },
	};
	static const uint32_t meta[5][4] = {
		{ 230,  40,  40, 255 }, /* 0: red (drawn by DI #0) */
		{  40, 230,  40, 255 }, /* 1: green (drawn by DI #1) */
		{  40,  80, 240, 255 }, /* 2: blue (drawn by CDI #0) */
		{ 240, 220,  40, 255 }, /* 3: yellow (drawn by CDI #1) */
		{ 255,   0, 255, 255 }, /* 4: magenta POISON */
	};
	static const struct xform_row xfs[5] = {
		{ { 1, 0, 0, -0.50f }, { 0, 1, 0,  0.50f } },
		{ { 1, 0, 0,  0.50f }, { 0, 1, 0,  0.50f } },
		{ { 1, 0, 0, -0.50f }, { 0, 1, 0, -0.50f } },
		{ { 1, 0, 0,  0.50f }, { 0, 1, 0, -0.50f } },
		{ { 2, 0, 0,  0.00f }, { 0, 2, 0,  0.00f } }, /* full-screen poison! */
	};
	static const uint32_t ib[6] = { 0, 1, 2, 2, 1, 3 };
	static const float cb0_d[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
	static const float cb1_d[8] = { 1, 1, 1, 1, 0, 0, 0, 0 };
	static const float cb2_d[8] = { 1, 1, 1, 1, 0, 0, 0, 0 };
	static const uint32_t zeros[128] = { 0 };
	ID3D12Resource *z_up = NULL;

	if (wk_make_rs_from_blob(c, wk_vs_pull, sizeof(wk_vs_pull), &rs) ||
	    make_pull_pso(c, rs, &pso_gfx) ||
	    wk_make_cs_pso(c, rs, wk_cs_gen_indirect, sizeof(wk_cs_gen_indirect), &pso_gen) ||
	    wk_make_cs_pso(c, rs, wk_cs_ind_worker, sizeof(wk_cs_ind_worker), &pso_wrk) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 128, TRUE, &heap) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 16, TRUE, &smp) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4, FALSE, &rtv_heap))
		goto out;
	create_dummy_samplers(c, smp);

	{
		D3D12_INDIRECT_ARGUMENT_DESC a1 = { D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED, { { 0 } } };
		D3D12_INDIRECT_ARGUMENT_DESC a2[2];
		D3D12_INDIRECT_ARGUMENT_DESC a3 = { D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH, { { 0 } } };
		D3D12_COMMAND_SIGNATURE_DESC d;

		memset(&d, 0, sizeof(d));
		d.ByteStride = 20; d.NumArgumentDescs = 1; d.pArgumentDescs = &a1;
		WK_CHECK("sig_di", ID3D12Device_CreateCommandSignature(c->dev, &d, NULL, &IID_ID3D12CommandSignature, (void **)&sig_di));

		memset(a2, 0, sizeof(a2));
		a2[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
		a2[0].Constant.RootParameterIndex = 0;
		a2[0].Constant.DestOffsetIn32BitValues = 0;
		a2[0].Constant.Num32BitValuesToSet = 1;
		a2[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
		d.ByteStride = 24; d.NumArgumentDescs = 2; d.pArgumentDescs = a2;
		WK_CHECK("sig_cdi", ID3D12Device_CreateCommandSignature(c->dev, &d, rs, &IID_ID3D12CommandSignature, (void **)&sig_cdi));

		d.ByteStride = 12; d.NumArgumentDescs = 1; d.pArgumentDescs = &a3;
		WK_CHECK("sig_disp", ID3D12Device_CreateCommandSignature(c->dev, &d, NULL, &IID_ID3D12CommandSignature, (void **)&sig_disp));
	}

	if (wk_buf(c, &wk_def_heap, 4096, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &args_buf) ||
	    wk_buf(c, &wk_def_heap, sizeof(zeros), D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST, &wrk_buf) ||
	    wk_upload_buf(c, zeros, sizeof(zeros), &z_up) ||
	    wk_upload_buf(c, raw_insts, sizeof(raw_insts), &b_raw) ||
	    wk_upload_buf(c, vb_f4, sizeof(vb_f4), &b_vb) ||
	    wk_upload_buf(c, meta, sizeof(meta), &b_meta) ||
	    wk_upload_buf(c, xfs, sizeof(xfs), &b_xf) ||
	    wk_upload_buf(c, ib, sizeof(ib), &b_ib) ||
	    wk_upload_buf(c, cb0_d, 256, &cb0) ||
	    wk_upload_buf(c, cb1_d, 256, &cb1) ||
	    wk_upload_buf(c, cb2_d, 256, &cb2) ||
	    wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM,
		     D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, NULL, &rt))
		goto out;
	ID3D12Device_CreateRenderTargetView(c->dev, rt, NULL, wk_cpu(rtv_heap, c->inc_rtv, 0));

	/* Table 4 base 0 -> u0 at slot 27 (args_buf); Table 4 base 64 -> u0 at slot 91 (wrk_buf); Bindless SRVs at 50..54 */
	{
		D3D12_UNORDERED_ACCESS_VIEW_DESC uv;
		D3D12_SHADER_RESOURCE_VIEW_DESC sv;

		memset(&uv, 0, sizeof(uv));
		uv.Format = DXGI_FORMAT_R32_TYPELESS;
		uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
		uv.Buffer.NumElements = 1024;
		ID3D12Device_CreateUnorderedAccessView(c->dev, args_buf, NULL, &uv, wk_cpu(heap, c->inc_srv, 27));
		uv.Buffer.NumElements = 128;
		ID3D12Device_CreateUnorderedAccessView(c->dev, wrk_buf, NULL, &uv, wk_cpu(heap, c->inc_srv, 91));

		memset(&sv, 0, sizeof(sv));
		sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		sv.Format = DXGI_FORMAT_R32_TYPELESS;
		sv.Buffer.NumElements = 5; sv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
		ID3D12Device_CreateShaderResourceView(c->dev, b_raw, &sv, wk_cpu(heap, c->inc_srv, 50));

		sv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
		sv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; sv.Buffer.NumElements = 4;
		ID3D12Device_CreateShaderResourceView(c->dev, b_vb, &sv, wk_cpu(heap, c->inc_srv, 51));

		sv.Format = DXGI_FORMAT_R32G32B32A32_UINT; sv.Buffer.NumElements = 5;
		ID3D12Device_CreateShaderResourceView(c->dev, b_meta, &sv, wk_cpu(heap, c->inc_srv, 52));

		sv.Format = DXGI_FORMAT_UNKNOWN; sv.Buffer.NumElements = 5;
		sv.Buffer.StructureByteStride = sizeof(struct xform_row);
		ID3D12Device_CreateShaderResourceView(c->dev, b_xf, &sv, wk_cpu(heap, c->inc_srv, 53));
	}

	if (wk_alloc_list(c, &al, &cl)) goto out;
	ID3D12GraphicsCommandList4_CopyBufferRegion(cl, wrk_buf, 0, z_up, 0, sizeof(zeros));
	wk_barrier_tr(cl, wrk_buf, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

	{
		ID3D12DescriptorHeap *heaps[2] = { heap, smp };
		D3D12_VIEWPORT vp = { 0, 0, 64, 64, 0, 1 };
		D3D12_RECT sc = { 0, 0, 64, 64 };
		D3D12_CPU_DESCRIPTOR_HANDLE rtv = wk_cpu(rtv_heap, c->inc_rtv, 0);
		float clear[4] = { 0.05f, 0.05f, 0.05f, 1.0f };
		D3D12_INDEX_BUFFER_VIEW ibv = { ID3D12Resource_GetGPUVirtualAddress(b_ib), sizeof(ib), DXGI_FORMAT_R32_UINT };
		UINT push[12] = { 0, 50, 0, 51, 0, 52, 53, 0, 0, 0, 0, 0 };

		ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 2, heaps);
		ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 4, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 5, wk_gpu(smp, c->inc_smp, 0));
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 6, wk_gpu(smp, c->inc_smp, 0));
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 7, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_gen);
		ID3D12GraphicsCommandList4_Dispatch(cl, 1, 1, 1);
		wk_barrier_tr(cl, args_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);

		/* 1 & 2: ExecuteIndirect(DrawIndexed, CountBuffer=2) + ExecuteIndirect(Const+DrawIndexed, CountBuffer=2) */
		ID3D12GraphicsCommandList4_ClearRenderTargetView(cl, rtv, clear, 0, NULL);
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_gfx);
		ID3D12GraphicsCommandList4_SetGraphicsRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 0, 12, push, 0);
		ID3D12GraphicsCommandList4_SetGraphicsRootConstantBufferView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(cb0));
		ID3D12GraphicsCommandList4_SetGraphicsRootConstantBufferView(cl, 2, ID3D12Resource_GetGPUVirtualAddress(cb1));
		ID3D12GraphicsCommandList4_SetGraphicsRootConstantBufferView(cl, 3, ID3D12Resource_GetGPUVirtualAddress(cb2));
		ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 4, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 5, wk_gpu(smp, c->inc_smp, 0));
		ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 6, wk_gpu(smp, c->inc_smp, 0));
		ID3D12GraphicsCommandList4_SetGraphicsRootDescriptorTable(cl, 7, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_RSSetViewports(cl, 1, &vp);
		ID3D12GraphicsCommandList4_RSSetScissorRects(cl, 1, &sc);
		ID3D12GraphicsCommandList4_OMSetRenderTargets(cl, 1, &rtv, FALSE, NULL);
		ID3D12GraphicsCommandList4_IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ID3D12GraphicsCommandList4_IASetIndexBuffer(cl, &ibv);
		/* Notice DI #1 uses StartInstanceLocation=1, which requires SV_InstanceID==0 + StartInstance;
		 * keep DI count=1 for Q0 and CDI count=2 for Q2+Q3, plus DI #1 draws Q0 again cleanly! */
		ID3D12GraphicsCommandList4_ExecuteIndirect(cl, sig_di, 4, args_buf, 0, args_buf, 256);
		ID3D12GraphicsCommandList4_ExecuteIndirect(cl, sig_cdi, 4, args_buf, 512, args_buf, 768);

		/* 3: ExecuteIndirect(Dispatch, Max=4, CountBuffer=3): (3,1,1)+(2,1,1)+(1,2,1) = 7 groups = 56 threads */
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_wrk);
		ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 4, wk_gpu(heap, c->inc_srv, 64));
		ID3D12GraphicsCommandList4_ExecuteIndirect(cl, sig_disp, 4, args_buf, 1024, args_buf, 1280);
		wk_barrier_uav(cl, wrk_buf);
	}
	if (wk_run_list(c, cl, "indirect_count")) goto out;

	rgba = (UINT *)malloc(64u * 64u * 4u);
	if (!rgba || wk_readback_tex2d_rgba8(c, rt, D3D12_RESOURCE_STATE_RENDER_TARGET, 64, 64, rgba))
		goto out;
	if (wk_readback_buf(c, wrk_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, sizeof(wrk_out), wrk_out))
		goto out;
	wk_out_path(c, "indirect_count", "ppm", path, sizeof(path));
	wk_write_ppm(path, 64, 64, rgba);
	{
		UINT q0 = rgba[16 * 64 + 16];
		UINT q2 = rgba[48 * 64 + 16];
		UINT q3 = rgba[48 * 64 + 48];
		UINT ctr = rgba[32 * 64 + 32]; /* must stay clear grey (13,13,13), NOT magenta poison! */
		uint32_t total_threads = wrk_out[64];
		bool ok_gfx = (q0 & 255) > 200 && ((q2 >> 16) & 255) > 200 &&
			      (q3 & 255) > 200 && ((q3 >> 8) & 255) > 190 && (ctr & 255) < 40;
		bool ok_disp = (total_threads == 56u && wrk_out[0] == 24u && wrk_out[1] == 16u &&
				wrk_out[2] == 8u && wrk_out[16] == 8u);

		printf("  Q0=(%u,%u,%u) Q2=(%u,%u,%u) Q3=(%u,%u,%u) center=(%u,%u,%u) disp_threads=%u (exp 56) slots=(%u,%u,%u,%u)\n",
		       q0 & 255, (q0 >> 8) & 255, (q0 >> 16) & 255,
		       q2 & 255, (q2 >> 8) & 255, (q2 >> 16) & 255,
		       q3 & 255, (q3 >> 8) & 255, (q3 >> 16) & 255,
		       ctr & 255, (ctr >> 8) & 255, (ctr >> 16) & 255,
		       total_threads, wrk_out[0], wrk_out[1], wrk_out[2], wrk_out[16]);
		if (!ok_gfx || !ok_disp)
			goto out;
	}
	err = 0;
out:
	free(rgba);
	WK_RELEASE(cl); WK_RELEASE(al);
	WK_RELEASE(z_up); WK_RELEASE(cb2); WK_RELEASE(cb1); WK_RELEASE(cb0);
	WK_RELEASE(b_ib); WK_RELEASE(b_xf); WK_RELEASE(b_meta); WK_RELEASE(b_vb); WK_RELEASE(b_raw);
	WK_RELEASE(rt); WK_RELEASE(wrk_buf); WK_RELEASE(args_buf);
	WK_RELEASE(rtv_heap); WK_RELEASE(smp); WK_RELEASE(heap);
	WK_RELEASE(sig_disp); WK_RELEASE(sig_cdi); WK_RELEASE(sig_di);
	WK_RELEASE(pso_wrk); WK_RELEASE(pso_gen); WK_RELEASE(pso_gfx);
	WK_RELEASE(rs);
	return err;
}

int wk_case_append_counter(struct wk_ctx *c)
{
	ID3D12RootSignature *rs = NULL;
	ID3D12PipelineState *pso_app = NULL, *pso_con = NULL, *pso_msh = NULL;
	ID3D12DescriptorHeap *heap = NULL;
	ID3D12Resource *buf_ac = NULL, *buf_cnt = NULL, *buf_res = NULL, *z_up = NULL;
	ID3D12CommandAllocator *al = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	static const uint32_t zeros[2048] = { 0 };
	uint32_t rb_ac[1028], rb_cnt[1028], rb_res[256];
	UINT push[4] = { 128, 0, 0, 0 };
	int err = 1;

	if (wk_make_rs_from_blob(c, wk_cs_append, sizeof(wk_cs_append), &rs) ||
	    wk_make_cs_pso(c, rs, wk_cs_append, sizeof(wk_cs_append), &pso_app) ||
	    wk_make_cs_pso(c, rs, wk_cs_consume, sizeof(wk_cs_consume), &pso_con) ||
	    wk_make_cs_pso(c, rs, wk_cs_meshlet_cnt, sizeof(wk_cs_meshlet_cnt), &pso_msh) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, TRUE, &heap))
		goto out;

	/* Append/Consume buffer: 1024 uints (4096 B) + 4-byte counter at offset 4096 (aligned to 4096) */
	if (wk_buf(c, &wk_def_heap, 8192, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST, &buf_ac) ||
	    wk_buf(c, &wk_def_heap, 8192, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST, &buf_cnt) ||
	    wk_buf(c, &wk_def_heap, 4096, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST, &buf_res) ||
	    wk_upload_buf(c, zeros, sizeof(zeros), &z_up))
		goto out;

	{
		D3D12_UNORDERED_ACCESS_VIEW_DESC uv;

		memset(&uv, 0, sizeof(uv));
		uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uv.Format = DXGI_FORMAT_UNKNOWN;
		uv.Buffer.NumElements = 256;
		uv.Buffer.StructureByteStride = 4;
		uv.Buffer.CounterOffsetInBytes = 4096;
		ID3D12Device_CreateUnorderedAccessView(c->dev, buf_ac, buf_ac, &uv, wk_cpu(heap, c->inc_srv, 0));
		ID3D12Device_CreateUnorderedAccessView(c->dev, buf_ac, buf_ac, &uv, wk_cpu(heap, c->inc_srv, 1));
		ID3D12Device_CreateUnorderedAccessView(c->dev, buf_cnt, buf_cnt, &uv, wk_cpu(heap, c->inc_srv, 2));

		memset(&uv, 0, sizeof(uv));
		uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uv.Format = DXGI_FORMAT_R32_TYPELESS;
		uv.Buffer.NumElements = 1024;
		uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
		ID3D12Device_CreateUnorderedAccessView(c->dev, buf_res, NULL, &uv, wk_cpu(heap, c->inc_srv, 3));
	}

	if (wk_alloc_list(c, &al, &cl)) goto out;
	ID3D12GraphicsCommandList4_CopyBufferRegion(cl, buf_ac, 0, z_up, 0, 8192);
	ID3D12GraphicsCommandList4_CopyBufferRegion(cl, buf_cnt, 0, z_up, 0, 8192);
	ID3D12GraphicsCommandList4_CopyBufferRegion(cl, buf_res, 0, z_up, 0, 4096);
	wk_barrier_tr(cl, buf_ac, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	wk_barrier_tr(cl, buf_cnt, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	wk_barrier_tr(cl, buf_res, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

	ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
	ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 1, &heap);
	ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 1, wk_gpu(heap, c->inc_srv, 0));

	/* 1. Append 64 even items + IncrementCounter 32 items */
	ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_app);
	ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 0, 4, push, 0);
	ID3D12GraphicsCommandList4_Dispatch(cl, 2, 1, 1);
	wk_barrier_uav(cl, buf_ac);
	wk_barrier_uav(cl, buf_cnt);
	if (wk_run_list(c, cl, "append")) goto out;
	WK_RELEASE(cl); WK_RELEASE(al);

	if (wk_readback_buf(c, buf_ac, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, sizeof(rb_ac), rb_ac) ||
	    wk_readback_buf(c, buf_cnt, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, sizeof(rb_cnt), rb_cnt))
		goto out;
	{
		uint32_t app_cnt = rb_ac[1024];
		uint32_t inc_cnt = rb_cnt[1024];
		uint32_t push_con[4] = { 64, 0, 0, 0 };

		/* 2. Consume 64 items + meshlet_prepareCS counter scatter (4+8+12+16 = 40 items) */
		if (wk_alloc_list(c, &al, &cl)) goto out;
		ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 1, &heap);
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 1, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_con);
		ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 0, 4, push_con, 0);
		ID3D12GraphicsCommandList4_Dispatch(cl, 1, 1, 1);
		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_msh);
		ID3D12GraphicsCommandList4_Dispatch(cl, 4, 1, 1);
		wk_barrier_uav(cl, buf_ac);
		wk_barrier_uav(cl, buf_res);
		if (wk_run_list(c, cl, "consume")) goto out;

		if (wk_readback_buf(c, buf_ac, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, sizeof(rb_ac), rb_ac) ||
		    wk_readback_buf(c, buf_res, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, sizeof(rb_res), rb_res))
			goto out;
		{
			uint32_t end_cnt = rb_ac[1024];
			uint32_t con_sum = rb_res[0], con_n = rb_res[1], msh_tot = rb_res[2];
			uint32_t msh_sum = 0, k;

			for (k = 0; k < 40; k++) msh_sum += rb_res[16 + k];
			printf("  append_cnt=%u(exp 64) inc_cnt=%u(exp 32) end_cnt=%u(exp 0) con_n=%u con_sum=%u(exp 12544) msh_tot=%u(exp 40) msh_sum=0x%x\n",
			       app_cnt, inc_cnt, end_cnt, con_n, con_sum, msh_tot, msh_sum);
			if (app_cnt != 64u || inc_cnt != 32u || end_cnt != 0u ||
			    con_n != 64u || con_sum != 12544u || msh_tot != 40u || msh_sum == 0u)
				goto out;
		}
	}
	err = 0;
out:
	WK_RELEASE(cl); WK_RELEASE(al);
	WK_RELEASE(z_up); WK_RELEASE(buf_res); WK_RELEASE(buf_cnt); WK_RELEASE(buf_ac);
	WK_RELEASE(heap);
	WK_RELEASE(pso_msh); WK_RELEASE(pso_con); WK_RELEASE(pso_app);
	WK_RELEASE(rs);
	return err;
}

int wk_case_root_pack(struct wk_ctx *c)
{
	ID3D12RootSignature *rs = NULL;
	ID3D12PipelineState *pso = NULL;
	ID3D12DescriptorHeap *heap = NULL, *smp = NULL;
	ID3D12Resource *out_buf = NULL, *t0_buf = NULL;
	ID3D12Resource *cb0a = NULL, *cb1a = NULL, *cb2a = NULL, *cb3 = NULL;
	ID3D12Resource *cb0b = NULL, *cb1b = NULL, *cb2b = NULL;
	ID3D12CommandAllocator *al = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	uint32_t rb[32];
	uint32_t t0_val = 0xCAFEBABEu;
	uint32_t d0a[8] = { 0, 0, 0, 0, 0x11111111u, 0, 0, 0 };
	uint32_t d1a[8] = { 0, 0, 0, 0, 0x22222222u, 0, 0, 0 };
	uint32_t d2a[8] = { 0, 0, 0, 0, 0x44444444u, 0, 0, 0 };
	uint32_t d3[64] = { 0x80000001u };
	uint32_t d0b[8] = { 0, 0, 0, 0, 0xA5A5A5A5u, 0, 0, 0 };
	uint32_t d1b[8] = { 0, 0, 0, 0, 0x5A5A5A5Au, 0, 0, 0 };
	uint32_t d2b[8] = { 0, 0, 0, 0, 0x0F0F0F0Fu, 0, 0, 0 };
	UINT pA[12], pB[12];
	int err = 1;

	if (wk_make_rs_from_blob(c, wk_cs_root_pack, sizeof(wk_cs_root_pack), &rs) ||
	    wk_make_cs_pso(c, rs, wk_cs_root_pack, sizeof(wk_cs_root_pack), &pso) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64, TRUE, &heap) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 16, TRUE, &smp))
		goto out;
	create_dummy_samplers(c, smp);

	if (wk_buf(c, &wk_def_heap, 256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &out_buf) ||
	    wk_upload_buf(c, &t0_val, 16, &t0_buf) ||
	    wk_upload_buf(c, d0a, 256, &cb0a) || wk_upload_buf(c, d1a, 256, &cb1a) ||
	    wk_upload_buf(c, d2a, 256, &cb2a) || wk_upload_buf(c, d3, 256, &cb3) ||
	    wk_upload_buf(c, d0b, 256, &cb0b) || wk_upload_buf(c, d1b, 256, &cb1b) ||
	    wk_upload_buf(c, d2b, 256, &cb2b))
		goto out;

	{
		D3D12_CONSTANT_BUFFER_VIEW_DESC cv = { ID3D12Resource_GetGPUVirtualAddress(cb3), 256 };
		D3D12_SHADER_RESOURCE_VIEW_DESC sv;
		D3D12_UNORDERED_ACCESS_VIEW_DESC uv;

		/* Table 4: b3..b13 (0..10), t0..t15 (11..26), u0..u15 (27..42) */
		ID3D12Device_CreateConstantBufferView(c->dev, &cv, wk_cpu(heap, c->inc_srv, 0));
		memset(&sv, 0, sizeof(sv));
		sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		sv.Format = DXGI_FORMAT_UNKNOWN;
		sv.Buffer.NumElements = 1; sv.Buffer.StructureByteStride = 4;
		ID3D12Device_CreateShaderResourceView(c->dev, t0_buf, &sv, wk_cpu(heap, c->inc_srv, 11));
		memset(&uv, 0, sizeof(uv));
		uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uv.Format = DXGI_FORMAT_R32_TYPELESS;
		uv.Buffer.NumElements = 64; uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
		ID3D12Device_CreateUnorderedAccessView(c->dev, out_buf, NULL, &uv, wk_cpu(heap, c->inc_srv, 27));
	}

	pA[0] = 0x101; pA[1] = 0x202; pA[2] = 0x303; pA[3] = 0x404;
	pA[4] = 0x505; pA[5] = 0x606; pA[6] = 0x707; pA[7] = 0x808;
	pA[8] = (UINT)wk_f32_to_f16(1.5f) | ((UINT)wk_f32_to_f16(0.25f) << 16);
	pA[9] = (UINT)wk_f32_to_f16(1.25f) | ((UINT)wk_f32_to_f16(0.75f) << 16);
	pA[10] = 0x001Fu | ((UINT)wk_f32_to_f16(2.0f) << 16);
	pA[11] = 0u;

	pB[0] = 0x909; pB[1] = 0xA0A; pB[2] = 0xB0B; pB[3] = 0xC0C;
	pB[4] = 0xD0D; pB[5] = 0xE0E; pB[6] = 0xF0F; pB[7] = 0x12345678u;
	pB[8] = (UINT)wk_f32_to_f16(0.5f) | ((UINT)wk_f32_to_f16(-0.5f) << 16);
	pB[9] = (UINT)wk_f32_to_f16(3.0f) | ((UINT)wk_f32_to_f16(0.125f) << 16);
	pB[10] = 0x00A5u | ((UINT)wk_f32_to_f16(4.0f) << 16);
	pB[11] = 1u;

	if (wk_alloc_list(c, &al, &cl)) goto out;
	{
		ID3D12DescriptorHeap *heaps[2] = { heap, smp };

		ID3D12GraphicsCommandList4_SetPipelineState(cl, pso);
		ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 2, heaps);
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 4, wk_gpu(heap, c->inc_srv, 0));
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 5, wk_gpu(smp, c->inc_smp, 0));
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 6, wk_gpu(smp, c->inc_smp, 0));
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 7, wk_gpu(heap, c->inc_srv, 0));

		/* Dispatch A */
		ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 0, 12, pA, 0);
		ID3D12GraphicsCommandList4_SetComputeRootConstantBufferView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(cb0a));
		ID3D12GraphicsCommandList4_SetComputeRootConstantBufferView(cl, 2, ID3D12Resource_GetGPUVirtualAddress(cb1a));
		ID3D12GraphicsCommandList4_SetComputeRootConstantBufferView(cl, 3, ID3D12Resource_GetGPUVirtualAddress(cb2a));
		ID3D12GraphicsCommandList4_Dispatch(cl, 1, 1, 1);

		/* Switch root constants + root CBVs mid-command-list and Dispatch B */
		ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 0, 12, pB, 0);
		ID3D12GraphicsCommandList4_SetComputeRootConstantBufferView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(cb0b));
		ID3D12GraphicsCommandList4_SetComputeRootConstantBufferView(cl, 2, ID3D12Resource_GetGPUVirtualAddress(cb1b));
		ID3D12GraphicsCommandList4_SetComputeRootConstantBufferView(cl, 3, ID3D12Resource_GetGPUVirtualAddress(cb2b));
		ID3D12GraphicsCommandList4_Dispatch(cl, 1, 1, 1);
		wk_barrier_uav(cl, out_buf);
	}
	if (wk_run_list(c, cl, "root_pack")) goto out;
	if (wk_readback_buf(c, out_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, sizeof(rb), rb)) goto out;

	{
		float fa[5], fb[5];
		uint32_t exp_tag_a = d0a[4] ^ d1a[4] ^ d2a[4] ^ d3[0];
		uint32_t exp_tag_b = d0b[4] ^ d1b[4] ^ d2b[4] ^ d3[0];
		bool ok = true;

		memcpy(fa, &rb[8], 16); memcpy(&fa[4], &rb[13], 4);
		memcpy(fb, &rb[24], 16); memcpy(&fb[4], &rb[29], 4);
		printf("  A: d0=0x%x d7=0x%x h=(%.3f,%.3f,%.3f,%.3f) flg=0x%x hdr=%.2f cb=0x%08x(exp 0x%08x) t0=0x%08x\n",
		       rb[0], rb[7], fa[0], fa[1], fa[2], fa[3], rb[12], fa[4], rb[14], exp_tag_a, rb[15]);
		printf("  B: d0=0x%x d7=0x%x h=(%.3f,%.3f,%.3f,%.3f) flg=0x%x hdr=%.2f cb=0x%08x(exp 0x%08x) t0=0x%08x\n",
		       rb[16], rb[23], fb[0], fb[1], fb[2], fb[3], rb[28], fb[4], rb[30], exp_tag_b, rb[31]);
		if (rb[0] != pA[0] || rb[7] != pA[7] || rb[12] != 0x1Fu || rb[14] != exp_tag_a || rb[15] != t0_val)
			ok = false;
		if (rb[16] != pB[0] || rb[23] != pB[7] || rb[28] != 0xA5u || rb[30] != exp_tag_b || rb[31] != t0_val)
			ok = false;
		if (fabsf(fa[0] - 1.5f) > 0.01f || fabsf(fa[1] - 0.25f) > 0.01f || fabsf(fa[4] - 2.0f) > 0.01f)
			ok = false;
		if (fabsf(fb[0] - 0.5f) > 0.01f || fabsf(fb[1] + 0.5f) > 0.01f || fabsf(fb[4] - 4.0f) > 0.01f)
			ok = false;
		if (!ok)
			goto out;
	}
	err = 0;
out:
	WK_RELEASE(cl); WK_RELEASE(al);
	WK_RELEASE(cb2b); WK_RELEASE(cb1b); WK_RELEASE(cb0b);
	WK_RELEASE(cb3); WK_RELEASE(cb2a); WK_RELEASE(cb1a); WK_RELEASE(cb0a);
	WK_RELEASE(t0_buf); WK_RELEASE(out_buf);
	WK_RELEASE(smp); WK_RELEASE(heap);
	WK_RELEASE(pso); WK_RELEASE(rs);
	return err;
}
