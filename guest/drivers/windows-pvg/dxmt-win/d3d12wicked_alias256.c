// SPDX-License-Identifier: MIT
// Group 1: alias_256m_all
// A 64 KiB placed alias at offset 0 (start) and another 64 KiB placed alias
// at 64 MiB (middle) of a 256 MiB placed parent buffer, testing every access path:
//   - Copy queue upload BEFORE and AFTER aliases are created
//   - CopyBufferRegion source and target (upload->parent, parent->parent across alias, parent->readback)
//   - Root CBV, Root SRV, Root UAV
//   - Descriptor-table (bounded + unbounded bindless) raw, structured, and typed Buffer<T>
//     SRV & UAV with large FirstElement (0, 8 MiB, 64 MiB, 72 MiB, 208 MiB)
//   - Input-Assembler Vertex Buffer View (whole 256 MiB parent + sub-VA)
//   - ExecuteIndirect (DISPATCH and DRAW_INDEXED) with args & count inside parent
//   - Release of both aliases while the 256 MiB parent continues (full re-check in Phase B).

#include "d3d12wicked.h"
#include "wicked/wicked_shaders.h"

#define AL_PARENT_SZ (256ull * 1024ull * 1024ull)
#define AL_ALIAS_SZ  (64ull * 1024ull)
#define AL_MID_OFF   (64ull * 1024ull * 1024ull)
#define AL_NREG      5u

static const UINT64 al_reg_off[AL_NREG] = {
	0ull,                      /* R0: 0 MiB   (under alias_start) */
	8ull * 1024ull * 1024ull,  /* R1: 8 MiB   (> 4 MiB) */
	64ull * 1024ull * 1024ull, /* R2: 64 MiB  (under alias_mid) */
	72ull * 1024ull * 1024ull, /* R3: 72 MiB  (> 64 MiB, past alias_mid) */
	208ull * 1024ull * 1024ull /* R4: 208 MiB (> 200 MiB) */
};

static const char *const al_reg_name[AL_NREG] = {
	"0M", "8M", "64M", "72M", "208M"
};

/* Sub-slot offsets inside each 64 KiB region (all 256-byte aligned) */
#define SUB_COPYQ_PRE   0x0000u
#define SUB_COPYQ_POST  0x0100u
#define SUB_COPY_DIR    0x0200u
#define SUB_ROOT_CBV    0x0400u
#define SUB_ROOT_SRV    0x0600u
#define SUB_ROOT_UAV    0x0800u
#define SUB_DESC_SRV    0x0A00u /* +0x00 raw, +0x10 struct, +0x20 u32, +0x30 u16, +0x40 f4, +0x50 un16 */
#define SUB_DESC_UAV    0x1000u /* +0x00..0x30 bounded, +0x40..0x70 bindless */
#define SUB_VBV         0x2000u /* 6 vertices * 32 B = 192 B */
#define SUB_IND_DISP    0x3000u /* D3D12_DISPATCH_ARGUMENTS (12 B) */
#define SUB_IND_DRAW    0x3020u /* D3D12_DRAW_INDEXED_ARGUMENTS (20 B) */
#define SUB_IND_IB      0x3040u /* 6 * uint16_t (12 B) */
#define SUB_IND_CNT     0x3080u /* uint32_t count = 1 (4 B) */

struct al_vtx {
	float pos[4];
	float col[4];
};

struct al_cb_data {
	UINT v0[4];
	UINT v1[4];
	float tint[4];
	UINT pad[52];
};

struct al_env {
	ID3D12RootSignature *cs_rs;
	ID3D12RootSignature *bl_rs;
	ID3D12RootSignature *gfx_rs;
	ID3D12PipelineState *pso_root_rd;
	ID3D12PipelineState *pso_root_wr;
	ID3D12PipelineState *pso_desc_srv;
	ID3D12PipelineState *pso_desc_uav;
	ID3D12PipelineState *pso_bl_srv;
	ID3D12PipelineState *pso_bl_uav;
	ID3D12PipelineState *pso_ind_disp;
	ID3D12PipelineState *pso_gfx;
	ID3D12CommandSignature *csig_disp;
	ID3D12CommandSignature *csig_draw;
	ID3D12DescriptorHeap *heap;
	ID3D12DescriptorHeap *rtv_h;
	ID3D12Resource *parent;
	ID3D12Resource *out_buf;
	ID3D12Resource *rt;
	ID3D12CommandQueue *copy_q;
	ID3D12Fence *copy_f;
	HANDLE copy_ev;
	UINT64 copy_val;
};

static int al_copyq_upload(struct wk_ctx *c, struct al_env *e, UINT64 dst_off, const void *data, UINT64 bytes)
{
	ID3D12Resource *up = NULL;
	ID3D12CommandAllocator *al = NULL;
	ID3D12GraphicsCommandList *cl = NULL;
	ID3D12CommandList *lists[1];
	int err = 1;

	if (wk_upload_buf(c, data, bytes, &up) ||
	    FAILED(ID3D12Device_CreateCommandAllocator(c->dev, D3D12_COMMAND_LIST_TYPE_COPY,
						       &IID_ID3D12CommandAllocator, (void **)&al)) ||
	    FAILED(ID3D12Device_CreateCommandList(c->dev, 0, D3D12_COMMAND_LIST_TYPE_COPY,
						  al, NULL, &IID_ID3D12GraphicsCommandList, (void **)&cl)))
		goto out;
	ID3D12GraphicsCommandList_CopyBufferRegion(cl, e->parent, dst_off, up, 0, bytes);
	if (FAILED(ID3D12GraphicsCommandList_Close(cl)))
		goto out;
	lists[0] = (ID3D12CommandList *)cl;
	ID3D12CommandQueue_ExecuteCommandLists(e->copy_q, 1, lists);
	e->copy_val++;
	if (FAILED(ID3D12CommandQueue_Signal(e->copy_q, e->copy_f, e->copy_val)))
		goto out;
	if (ID3D12Fence_GetCompletedValue(e->copy_f) < e->copy_val) {
		if (FAILED(ID3D12Fence_SetEventOnCompletion(e->copy_f, e->copy_val, e->copy_ev)) ||
		    WaitForSingleObject(e->copy_ev, c->timeout_ms) != WAIT_OBJECT_0) {
			printf("  FAIL: copy queue fence timeout at off=0x%llx\n", (unsigned long long)dst_off);
			goto out;
		}
	}
	err = 0;
out:
	WK_RELEASE(cl); WK_RELEASE(al); WK_RELEASE(up);
	return err;
}

static int al_readback_region(struct wk_ctx *c, ID3D12Resource *src, UINT64 src_off,
			      D3D12_RESOURCE_STATES state, UINT64 bytes, void *dst)
{
	ID3D12Resource *rb = NULL;
	ID3D12CommandAllocator *al = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	D3D12_RANGE rng = { 0, (SIZE_T)bytes };
	void *p = NULL;
	int err = 1;

	if (wk_buf(c, &wk_rb_heap, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &rb) ||
	    wk_alloc_list(c, &al, &cl))
		goto out;
	if (state != D3D12_RESOURCE_STATE_COPY_SOURCE)
		wk_barrier_tr(cl, src, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
	ID3D12GraphicsCommandList4_CopyBufferRegion(cl, rb, 0, src, src_off, bytes);
	if (state != D3D12_RESOURCE_STATE_COPY_SOURCE)
		wk_barrier_tr(cl, src, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
	if (wk_run_list(c, cl, "al_rb_reg") || FAILED(ID3D12Resource_Map(rb, 0, &rng, &p)))
		goto out;
	memcpy(dst, p, (size_t)bytes);
	ID3D12Resource_Unmap(rb, 0, NULL);
	err = 0;
out:
	WK_RELEASE(cl); WK_RELEASE(al); WK_RELEASE(rb);
	return err;
}

static void al_fill_tile_verts(struct al_vtx v[6], UINT row, UINT col, const float rgb[3])
{
	/* 5 columns across x=[2..62] (12 px each), 6 rows across y=[0..60] (10 px each) */
	float x0 = -1.0f + 2.0f * ((float)(2u + col * 12u + 1u) / 64.0f);
	float x1 = -1.0f + 2.0f * ((float)(2u + col * 12u + 11u) / 64.0f);
	float y0 =  1.0f - 2.0f * ((float)(row * 10u + 1u) / 64.0f);
	float y1 =  1.0f - 2.0f * ((float)(row * 10u + 9u) / 64.0f);
	static const int cx[6] = { 0, 1, 0, 0, 1, 1 };
	static const int cy[6] = { 0, 0, 1, 1, 0, 1 };
	int i;

	for (i = 0; i < 6; i++) {
		v[i].pos[0] = cx[i] ? x1 : x0;
		v[i].pos[1] = cy[i] ? y1 : y0;
		v[i].pos[2] = 0.5f;
		v[i].pos[3] = 1.0f;
		v[i].col[0] = rgb[0];
		v[i].col[1] = rgb[1];
		v[i].col[2] = rgb[2];
		v[i].col[3] = 1.0f;
	}
}

static const float al_tile_rgb[AL_NREG][3] = {
	{ 0.90f, 0.20f, 0.20f }, /* R0 red */
	{ 0.20f, 0.88f, 0.20f }, /* R1 green */
	{ 0.20f, 0.35f, 0.94f }, /* R2 blue */
	{ 0.94f, 0.84f, 0.18f }, /* R3 yellow */
	{ 0.18f, 0.88f, 0.90f }, /* R4 cyan */
};

static int al_populate_phase_data(struct wk_ctx *c, struct al_env *e, UINT phase)
{
	/* Upload fresh deterministic data for all 5 regions on DIRECT queue (plus Copy queue). */
	UINT64 staging_sz = 16384u * AL_NREG;
	unsigned char *buf = (unsigned char *)calloc(1, (size_t)staging_sz);
	ID3D12Resource *up = NULL;
	ID3D12CommandAllocator *al = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	UINT r;
	UINT seed = phase ? 0x20000000u : 0x10000000u;
	int err = 1;

	if (!buf)
		return 1;

	for (r = 0; r < AL_NREG; r++) {
		unsigned char *base = buf + (size_t)r * 16384u;
		struct al_cb_data *cb = (struct al_cb_data *)(base + SUB_ROOT_CBV);
		UINT *rsrv = (UINT *)(base + SUB_ROOT_SRV);
		unsigned char *dsrv = base + SUB_DESC_SRV;
		struct al_vtx *vtx = (struct al_vtx *)(base + SUB_VBV);
		D3D12_DISPATCH_ARGUMENTS *da = (D3D12_DISPATCH_ARGUMENTS *)(base + SUB_IND_DISP);
		D3D12_DRAW_INDEXED_ARGUMENTS *dr = (D3D12_DRAW_INDEXED_ARGUMENTS *)(base + SUB_IND_DRAW);
		uint16_t *ib = (uint16_t *)(base + SUB_IND_IB);
		UINT *cnt = (UINT *)(base + SUB_IND_CNT);
		UINT *rawp = (UINT *)(dsrv + 0x00u);
		UINT *stp  = (UINT *)(dsrv + 0x10u);
		UINT *u32p = (UINT *)(dsrv + 0x20u);
		uint16_t *u16p = (uint16_t *)(dsrv + 0x30u);
		float *f4p = (float *)(dsrv + 0x40u);
		uint16_t *unp = (uint16_t *)(dsrv + 0x50u);
		float tint = phase ? 0.80f : 1.00f;
		int i;

		cb->v0[0] = seed | 0x01000000u | (r << 8) | 0u;
		cb->v0[1] = seed | 0x01000000u | (r << 8) | 1u;
		cb->v0[2] = seed | 0x01000000u | (r << 8) | 2u;
		cb->v0[3] = seed | 0x01000000u | (r << 8) | 3u;
		cb->tint[0] = tint; cb->tint[1] = tint; cb->tint[2] = tint; cb->tint[3] = 1.0f;

		for (i = 0; i < 4; i++)
			rsrv[i] = seed | 0x02000000u | (r << 8) | (UINT)i;

		rawp[0] = seed | 0x03000000u | (r << 8) | 0x11u;
		stp[0]  = seed | 0x04000000u | (r << 8) | 0x20u;
		stp[1]  = seed | 0x04000000u | (r << 8) | 0x21u;
		stp[2]  = seed | 0x04000000u | (r << 8) | 0x22u;
		stp[3]  = seed | 0x04000000u | (r << 8) | 0x23u;
		u32p[0] = seed | 0x05000000u | (r << 8) | 0x33u;
		u16p[0] = (uint16_t)(0x1200u + phase * 0x100u + r * 0x10u + 1u);
		u16p[1] = (uint16_t)(0x1200u + phase * 0x100u + r * 0x10u + 2u);
		f4p[0] = 0.125f * (float)(r + 1u) + 0.0625f * (float)phase;
		f4p[1] = 0.250f * (float)(r + 1u);
		f4p[2] = 0.500f + 0.0625f * (float)r;
		f4p[3] = 1.000f;
		unp[0] = (uint16_t)(6553u * (r + 1u) + phase * 3276u);
		unp[1] = (uint16_t)(13107u * (r + 1u));
		unp[2] = (uint16_t)(32768u + r * 4096u);
		unp[3] = 65535u;

		/* 3 rows per phase: row0=whole VBV, row1=subVA VBV, row2=ExecuteIndirect draw */
		al_fill_tile_verts(vtx + 0,  phase * 3u + 0u, r, al_tile_rgb[r]);
		al_fill_tile_verts(vtx + 6,  phase * 3u + 1u, r, al_tile_rgb[r]);
		al_fill_tile_verts(vtx + 12, phase * 3u + 2u, r, al_tile_rgb[r]);

		da->ThreadGroupCountX = r + 1u;
		da->ThreadGroupCountY = 2u;
		da->ThreadGroupCountZ = 1u;

		dr->IndexCountPerInstance = 6u;
		dr->InstanceCount = 1u;
		dr->StartIndexLocation = 0u;
		dr->BaseVertexLocation = (INT)((al_reg_off[r] + SUB_VBV) / sizeof(struct al_vtx)) + 12;
		dr->StartInstanceLocation = 0u;

		for (i = 0; i < 6; i++)
			ib[i] = (uint16_t)i;
		cnt[0] = 1u;
	}

	if (wk_upload_buf(c, buf, staging_sz, &up))
		goto out;
	if (wk_alloc_list(c, &al, &cl))
		goto out;
	wk_barrier_tr(cl, e->parent, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
	for (r = 0; r < AL_NREG; r++) {
		UINT64 src_base = (UINT64)r * 16384u;
		/* Copy +0x0400..+0x3100 into parent at REG[r] (leaving +0x0000..+0x02FF intact) */
		ID3D12GraphicsCommandList4_CopyBufferRegion(cl, e->parent, al_reg_off[r] + SUB_ROOT_CBV,
							    up, src_base + SUB_ROOT_CBV, 16384u - SUB_ROOT_CBV);
	}
	wk_barrier_tr(cl, e->parent, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
	if (wk_run_list(c, cl, "al_pop_dir"))
		goto out;
	err = 0;
out:
	WK_RELEASE(cl); WK_RELEASE(al); WK_RELEASE(up);
	free(buf);
	return err;
}

static void al_uav_quad(struct wk_ctx *c, struct al_env *e, UINT64 base_off, UINT slot)
{
	D3D12_UNORDERED_ACCESS_VIEW_DESC uv;

	memset(&uv, 0, sizeof(uv));
	uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	uv.Format = DXGI_FORMAT_R32_TYPELESS;
	uv.Buffer.FirstElement = (base_off + 0x00u) / 4u; uv.Buffer.NumElements = 4u;
	uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
	ID3D12Device_CreateUnorderedAccessView(c->dev, e->parent, NULL, &uv, wk_cpu(e->heap, c->inc_srv, slot + 0u));

	uv.Format = DXGI_FORMAT_UNKNOWN; uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
	uv.Buffer.FirstElement = (base_off + 0x10u) / 16u; uv.Buffer.NumElements = 1u; uv.Buffer.StructureByteStride = 16u;
	ID3D12Device_CreateUnorderedAccessView(c->dev, e->parent, NULL, &uv, wk_cpu(e->heap, c->inc_srv, slot + 1u));

	uv.Format = DXGI_FORMAT_R32_UINT; uv.Buffer.StructureByteStride = 0u;
	uv.Buffer.FirstElement = (base_off + 0x20u) / 4u; uv.Buffer.NumElements = 4u;
	ID3D12Device_CreateUnorderedAccessView(c->dev, e->parent, NULL, &uv, wk_cpu(e->heap, c->inc_srv, slot + 2u));

	uv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	uv.Buffer.FirstElement = (base_off + 0x30u) / 16u; uv.Buffer.NumElements = 1u;
	ID3D12Device_CreateUnorderedAccessView(c->dev, e->parent, NULL, &uv, wk_cpu(e->heap, c->inc_srv, slot + 3u));
}

static void al_create_region_descs(struct wk_ctx *c, struct al_env *e, UINT r, UINT base_slot)
{
	D3D12_SHADER_RESOURCE_VIEW_DESC sv;
	D3D12_UNORDERED_ACCESS_VIEW_DESC uv;
	UINT64 sbase = al_reg_off[r] + SUB_DESC_SRV;
	UINT64 ubase = al_reg_off[r] + SUB_DESC_UAV;

	memset(&sv, 0, sizeof(sv));
	sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;

	sv.Format = DXGI_FORMAT_R32_TYPELESS; sv.Buffer.FirstElement = (sbase + 0x00u) / 4u;
	sv.Buffer.NumElements = 4u; sv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
	ID3D12Device_CreateShaderResourceView(c->dev, e->parent, &sv, wk_cpu(e->heap, c->inc_srv, base_slot + 0u));

	sv.Format = DXGI_FORMAT_UNKNOWN; sv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
	sv.Buffer.FirstElement = (sbase + 0x10u) / 16u; sv.Buffer.NumElements = 1u; sv.Buffer.StructureByteStride = 16u;
	ID3D12Device_CreateShaderResourceView(c->dev, e->parent, &sv, wk_cpu(e->heap, c->inc_srv, base_slot + 1u));

	sv.Format = DXGI_FORMAT_R32_UINT; sv.Buffer.StructureByteStride = 0u;
	sv.Buffer.FirstElement = (sbase + 0x20u) / 4u; sv.Buffer.NumElements = 4u;
	ID3D12Device_CreateShaderResourceView(c->dev, e->parent, &sv, wk_cpu(e->heap, c->inc_srv, base_slot + 2u));

	sv.Format = DXGI_FORMAT_R16_UINT;
	sv.Buffer.FirstElement = (sbase + 0x30u) / 2u; sv.Buffer.NumElements = 4u;
	ID3D12Device_CreateShaderResourceView(c->dev, e->parent, &sv, wk_cpu(e->heap, c->inc_srv, base_slot + 3u));

	sv.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
	sv.Buffer.FirstElement = (sbase + 0x40u) / 16u; sv.Buffer.NumElements = 1u;
	ID3D12Device_CreateShaderResourceView(c->dev, e->parent, &sv, wk_cpu(e->heap, c->inc_srv, base_slot + 4u));

	sv.Format = DXGI_FORMAT_R16G16B16A16_UNORM;
	sv.Buffer.FirstElement = (sbase + 0x50u) / 8u; sv.Buffer.NumElements = 1u;
	ID3D12Device_CreateShaderResourceView(c->dev, e->parent, &sv, wk_cpu(e->heap, c->inc_srv, base_slot + 5u));

	al_uav_quad(c, e, ubase + 0x00u, base_slot + 6u);
	al_uav_quad(c, e, ubase + 0x40u, base_slot + 11u);

	memset(&uv, 0, sizeof(uv));
	uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	uv.Format = DXGI_FORMAT_R32_TYPELESS;
	uv.Buffer.NumElements = 1024u;
	uv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
	ID3D12Device_CreateUnorderedAccessView(c->dev, e->out_buf, NULL, &uv, wk_cpu(e->heap, c->inc_srv, base_slot + 10u));
}

static void al_bind_cs(struct wk_ctx *c, struct al_env *e, ID3D12GraphicsCommandList4 *cl,
		       const UINT push[8], D3D12_GPU_VIRTUAL_ADDRESS cb,
		       D3D12_GPU_VIRTUAL_ADDRESS sr, D3D12_GPU_VIRTUAL_ADDRESS ua, UINT r)
{
	ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 0, 8, push, 0);
	ID3D12GraphicsCommandList4_SetComputeRootConstantBufferView(cl, 1, cb);
	ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 2, sr);
	ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 3, ua);
	ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 4, wk_gpu(e->heap, c->inc_srv, r * 16u));
}

static int al_run_phase(struct wk_ctx *c, struct al_env *e, UINT phase, const char *tag)
{
	ID3D12CommandAllocator *al = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	ID3D12Resource *zero_up = NULL;
	UINT zero_out[1024];
	UINT out_rb[1024];
	D3D12_GPU_VIRTUAL_ADDRESS pva = ID3D12Resource_GetGPUVirtualAddress(e->parent);
	UINT seed = phase ? 0x20000000u : 0x10000000u;
	UINT r;
	int fails = 0;

	memset(zero_out, 0, sizeof(zero_out));
	if (al_populate_phase_data(c, e, phase))
		return 1;
	if (wk_upload_buf(c, zero_out, sizeof(zero_out), &zero_up))
		return 1;

	/* Recreate descriptors for all 5 regions (16 slots per region, slots 0..79) */
	for (r = 0; r < AL_NREG; r++)
		al_create_region_descs(c, e, r, r * 16u);

	/* 1. Compute passes: Root CBV/SRV/UAV, Bounded Desc SRV/UAV, Bindless Desc SRV/UAV, ExecuteIndirect DISPATCH */
	if (wk_alloc_list(c, &al, &cl)) {
		WK_RELEASE(zero_up);
		return 1;
	}
	{
		ID3D12DescriptorHeap *heaps[1] = { e->heap };

		/* Clear out_buf to 0 */
		wk_barrier_tr(cl, e->out_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
		ID3D12GraphicsCommandList4_CopyBufferRegion(cl, e->out_buf, 0, zero_up, 0, sizeof(zero_out));
		wk_barrier_tr(cl, e->out_buf, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

		ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 1, heaps);

		/* --- READ-ONLY COMPUTE PASSES: parent in GENERIC_READ --- */
		wk_barrier_tr(cl, e->parent, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_GENERIC_READ);

		D3D12_GPU_VIRTUAL_ADDRESS out_tail = ID3D12Resource_GetGPUVirtualAddress(e->out_buf) + 3072u;
		D3D12_GPU_VIRTUAL_ADDRESS zva = ID3D12Resource_GetGPUVirtualAddress(zero_up);

		/* --- Root CBV & Root SRV reads (out_buf bytes 0..159, 5 * 32 B) --- */
		ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, e->cs_rs);
		ID3D12GraphicsCommandList4_SetPipelineState(cl, e->pso_root_rd);
		for (r = 0; r < AL_NREG; r++) {
			UINT push[8] = { r, 0u, 0, 0, 0, 0, 0, 0 };
			al_bind_cs(c, e, cl, push, pva + al_reg_off[r] + SUB_ROOT_CBV, pva + al_reg_off[r] + SUB_ROOT_SRV, out_tail, r);
			ID3D12GraphicsCommandList4_Dispatch(cl, 1, 1, 1);
		}

		/* --- Bounded descriptor-table SRV reads (out_buf bytes 256..575, slots 4..8 * 64 B) --- */
		ID3D12GraphicsCommandList4_SetPipelineState(cl, e->pso_desc_srv);
		for (r = 0; r < AL_NREG; r++) {
			UINT push[8] = { 4u + r, 0, 0, 0, 0, 0, 0, 0 };
			al_bind_cs(c, e, cl, push, pva + al_reg_off[r] + SUB_ROOT_CBV, pva + al_reg_off[r] + SUB_ROOT_SRV, out_tail, r);
			ID3D12GraphicsCommandList4_Dispatch(cl, 1, 1, 1);
		}

		/* --- Unbounded bindless SRV reads (out_buf bytes 640..959, slots 10..14 * 64 B) --- */
		ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, e->bl_rs);
		ID3D12GraphicsCommandList4_SetPipelineState(cl, e->pso_bl_srv);
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 1, wk_gpu(e->heap, c->inc_srv, 0));
		for (r = 0; r < AL_NREG; r++) {
			UINT b = r * 16u;
			UINT push[8] = { 10u + r, b + 10u, b + 0u, b + 1u, b + 2u, b + 3u, b + 4u, b + 5u };
			ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 0, 8, push, 0);
			ID3D12GraphicsCommandList4_Dispatch(cl, 1, 1, 1);
		}

		/* --- ExecuteIndirect(DISPATCH) from parent (GENERIC_READ includes INDIRECT_ARGUMENT) --- */
		ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, e->cs_rs);
		ID3D12GraphicsCommandList4_SetPipelineState(cl, e->pso_ind_disp);
		for (r = 0; r < AL_NREG; r++) {
			UINT push[8] = { 1024u + r * 4u, 10u + r, 0, 0, 0, 0, 0, 0 };
			al_bind_cs(c, e, cl, push, pva + al_reg_off[r] + SUB_ROOT_CBV, pva + al_reg_off[r] + SUB_ROOT_SRV, out_tail, r);
			ID3D12GraphicsCommandList4_ExecuteIndirect(cl, e->csig_disp, 1u,
								   e->parent, al_reg_off[r] + SUB_IND_DISP,
								   e->parent, al_reg_off[r] + SUB_IND_CNT);
		}

		/* --- Graphics: IA VBV (whole 256M parent + subVA) + Graphics Root CBV + ExecuteIndirect(DRAW_INDEXED) --- */
		{
			D3D12_VIEWPORT vp = { 0, 0, 64, 64, 0, 1 };
			D3D12_RECT sc = { 0, 0, 64, 64 };
			D3D12_CPU_DESCRIPTOR_HANDLE r0 = wk_cpu(e->rtv_h, c->inc_rtv, 0);
			D3D12_VERTEX_BUFFER_VIEW vbv = { pva, (UINT)AL_PARENT_SZ, sizeof(struct al_vtx) };
			D3D12_INDEX_BUFFER_VIEW ibv;

			ID3D12GraphicsCommandList4_OMSetRenderTargets(cl, 1, &r0, FALSE, NULL);
			ID3D12GraphicsCommandList4_SetGraphicsRootSignature(cl, e->gfx_rs);
			ID3D12GraphicsCommandList4_SetPipelineState(cl, e->pso_gfx);
			ID3D12GraphicsCommandList4_RSSetViewports(cl, 1, &vp);
			ID3D12GraphicsCommandList4_RSSetScissorRects(cl, 1, &sc);
			ID3D12GraphicsCommandList4_IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

			/* Row 0: whole 256M parent VBV at base VA 0 */
			ID3D12GraphicsCommandList4_IASetVertexBuffers(cl, 0, 1, &vbv);
			for (r = 0; r < AL_NREG; r++) {
				ID3D12GraphicsCommandList4_SetGraphicsRootConstantBufferView(cl, 1, pva + al_reg_off[r] + SUB_ROOT_CBV);
				ID3D12GraphicsCommandList4_DrawInstanced(cl, 6, 1, (UINT)((al_reg_off[r] + SUB_VBV) / sizeof(struct al_vtx)), 0);
			}
			/* Row 1: sub-VA VBV at pva + REG[r] + SUB_VBV + 6*32 */
			for (r = 0; r < AL_NREG; r++) {
				D3D12_VERTEX_BUFFER_VIEW sub = { pva + al_reg_off[r] + SUB_VBV + 6u * sizeof(struct al_vtx),
								 6u * sizeof(struct al_vtx), sizeof(struct al_vtx) };
				ID3D12GraphicsCommandList4_IASetVertexBuffers(cl, 0, 1, &sub);
				ID3D12GraphicsCommandList4_SetGraphicsRootConstantBufferView(cl, 1, pva + al_reg_off[r] + SUB_ROOT_CBV);
				ID3D12GraphicsCommandList4_DrawInstanced(cl, 6, 1, 0, 0);
			}
			/* Row 2: ExecuteIndirect(DRAW_INDEXED) with args, count, IB, and whole VBV all inside parent */
			ID3D12GraphicsCommandList4_IASetVertexBuffers(cl, 0, 1, &vbv);
			for (r = 0; r < AL_NREG; r++) {
				ibv.BufferLocation = pva + al_reg_off[r] + SUB_IND_IB;
				ibv.SizeInBytes = 12u; ibv.Format = DXGI_FORMAT_R16_UINT;
				ID3D12GraphicsCommandList4_IASetIndexBuffer(cl, &ibv);
				ID3D12GraphicsCommandList4_SetGraphicsRootConstantBufferView(cl, 1, pva + al_reg_off[r] + SUB_ROOT_CBV);
				ID3D12GraphicsCommandList4_ExecuteIndirect(cl, e->csig_draw, 1u,
									   e->parent, al_reg_off[r] + SUB_IND_DRAW,
									   e->parent, al_reg_off[r] + SUB_IND_CNT);
			}
		}

		/* --- UAV WRITE PASSES: parent GENERIC_READ -> UNORDERED_ACCESS --- */
		wk_barrier_tr(cl, e->parent, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

		ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, e->cs_rs);
		ID3D12GraphicsCommandList4_SetPipelineState(cl, e->pso_root_wr);
		for (r = 0; r < AL_NREG; r++) {
			UINT m = seed | 0x06000000u | (r << 8);
			UINT push[8] = { 0u, m | 1u, m | 2u, m | 3u, m | 4u, 0, 0, 0 };
			al_bind_cs(c, e, cl, push, zva, zva, pva + al_reg_off[r] + SUB_ROOT_UAV, r);
			ID3D12GraphicsCommandList4_Dispatch(cl, 1, 1, 1);
		}

		ID3D12GraphicsCommandList4_SetPipelineState(cl, e->pso_desc_uav);
		for (r = 0; r < AL_NREG; r++) {
			float fvals[4] = { 0.25f * (float)(r + 1u), 0.50f, 0.75f, 1.0f - 0.1f * (float)phase };
			UINT fu[4], push[8], m = seed | 0x07000000u | (r << 8);
			memcpy(fu, fvals, sizeof(fu));
			push[0] = 0u; push[1] = m | 0x10u; push[2] = m | 0x20u; push[3] = m | 0x30u;
			push[4] = fu[0]; push[5] = fu[1]; push[6] = fu[2]; push[7] = fu[3];
			al_bind_cs(c, e, cl, push, zva, zva, pva + al_reg_off[r] + SUB_ROOT_UAV, r);
			ID3D12GraphicsCommandList4_Dispatch(cl, 1, 1, 1);
		}

		ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, e->bl_rs);
		ID3D12GraphicsCommandList4_SetPipelineState(cl, e->pso_bl_uav);
		ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 1, wk_gpu(e->heap, c->inc_srv, 0));
		for (r = 0; r < AL_NREG; r++) {
			UINT b = r * 16u;
			UINT push[8] = { b + 11u, b + 12u, b + 13u, b + 14u, seed | 0x08000000u | (r << 8) | 0x40u, 0, 0, 0 };
			ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 0, 8, push, 0);
			ID3D12GraphicsCommandList4_Dispatch(cl, 1, 1, 1);
		}

		wk_barrier_uav(cl, e->parent);
		wk_barrier_uav(cl, e->out_buf);
		wk_barrier_tr(cl, e->parent, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
	}
	if (wk_run_list(c, cl, tag)) {
		WK_RELEASE(cl); WK_RELEASE(al); WK_RELEASE(zero_up);
		return 1;
	}
	WK_RELEASE(cl);
	WK_RELEASE(al);
	WK_RELEASE(zero_up);

	/* Read back out_buf and check every single compute path */
	if (wk_readback_buf(c, e->out_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, sizeof(out_rb), out_rb))
		return 1;

	printf("  === Phase %s ===\n", tag);

	/* Verify Root CBV & Root SRV */
	for (r = 0; r < AL_NREG; r++) {
		UINT *p = &out_rb[r * 8u];
		UINT ecb = seed | 0x01000000u | (r << 8);
		UINT esr = seed | 0x02000000u | (r << 8);
		bool ok_cb = (p[0] == (ecb | 0u) && p[1] == (ecb | 1u) && p[2] == (ecb | 2u) && p[3] == (ecb | 3u));
		bool ok_sr = (p[4] == (esr | 0u) && p[5] == (esr | 1u) && p[6] == (esr | 2u) && p[7] == (esr | 3u));

		printf("  [%s] root_cbv(%s): got=0x%08x exp=0x%08x | root_srv(%s): got=0x%08x exp=0x%08x\n",
		       (ok_cb && ok_sr) ? "OK" : "DIFF",
		       al_reg_name[r], p[0], ecb, al_reg_name[r], p[4], esr);
		if (!ok_cb) fails++;
		if (!ok_sr) fails++;
	}

	/* Verify Bounded Desc SRV (slots 4..8) and Unbounded Bindless SRV (slots 10..14) */
	for (int mode = 0; mode < 2; mode++) {
		const char *mname = mode ? "bl_srv" : "desc_srv";
		UINT base_sl = mode ? 10u : 4u;

		for (r = 0; r < AL_NREG; r++) {
			UINT *p = &out_rb[(base_sl + r) * 16u];
			UINT eraw = seed | 0x03000000u | (r << 8) | 0x11u;
			UINT est0 = seed | 0x04000000u | (r << 8) | 0x20u;
			UINT eu32 = seed | 0x05000000u | (r << 8) | 0x33u;
			UINT eu16_0 = 0x1200u + phase * 0x100u + r * 0x10u + 1u;
			UINT eu16_1 = 0x1200u + phase * 0x100u + r * 0x10u + 2u;
			float gf4[4], gun[4];
			float ef4 = 0.125f * (float)(r + 1u) + 0.0625f * (float)phase;
			float eun = (float)(6553u * (r + 1u) + phase * 3276u) / 65535.0f;
			bool ok_raw, ok_st, ok_u32, ok_u16, ok_f4, ok_un;

			memcpy(gf4, &p[8], 16);
			memcpy(gun, &p[12], 16);
			ok_raw = (p[0] == eraw);
			ok_st  = (p[1] == est0 && p[2] == est0 + 1u && p[3] == est0 + 2u && p[4] == est0 + 3u);
			ok_u32 = (p[5] == eu32);
			ok_u16 = (p[6] == eu16_0 && p[7] == eu16_1);
			ok_f4  = (fabsf(gf4[0] - ef4) < 1e-4f && fabsf(gf4[3] - 1.0f) < 1e-4f);
			ok_un  = (fabsf(gun[0] - eun) < 1e-3f && fabsf(gun[3] - 1.0f) < 1e-3f);

			printf("  [%s] %s(%s): raw=%s(0x%x) st=%s(0x%x) u32=%s(0x%x) u16=%s(%u,%u) f4=%s(%.3f) un16=%s(%.3f)\n",
			       (ok_raw && ok_st && ok_u32 && ok_u16 && ok_f4 && ok_un) ? "OK" : "DIFF",
			       mname, al_reg_name[r],
			       ok_raw ? "ok" : "BAD", p[0],
			       ok_st  ? "ok" : "BAD", p[1],
			       ok_u32 ? "ok" : "BAD", p[5],
			       ok_u16 ? "ok" : "BAD", p[6], p[7],
			       ok_f4  ? "ok" : "BAD", gf4[0],
			       ok_un  ? "ok" : "BAD", gun[0]);
			if (!ok_raw || !ok_st || !ok_u32 || !ok_u16 || !ok_f4 || !ok_un)
				fails++;
		}
	}

	/* Verify ExecuteIndirect(DISPATCH) counts (out_buf[256..260]) */
	for (r = 0; r < AL_NREG; r++) {
		UINT got = out_rb[256u + r];
		UINT exp = (r + 1u) * 2u * (10u + r);
		bool ok = (got == exp);

		printf("  [%s] indirect_dispatch(%s): got=%u exp=%u\n", ok ? "OK" : "DIFF", al_reg_name[r], got, exp);
		if (!ok) fails++;
	}

	/* Verify Root UAV, Bounded Desc UAV, Bindless Desc UAV via CopyBufferRegion readback from parent */
	for (r = 0; r < AL_NREG; r++) {
		UINT ruav[4] = { 0 };
		unsigned char duav[128] = { 0 };
		UINT m_r = seed | 0x06000000u | (r << 8);
		UINT m_d = seed | 0x07000000u | (r << 8);
		UINT m_b = seed | 0x08000000u | (r << 8) | 0x40u;
		UINT *b_raw, *b_st, *b_u32, *l_raw, *l_st, *l_u32;
		float b_f4[4], l_f4[4];
		bool ok_ru, ok_du, ok_bu;

		if (al_readback_region(c, e->parent, al_reg_off[r] + SUB_ROOT_UAV, D3D12_RESOURCE_STATE_COMMON, 16, ruav) ||
		    al_readback_region(c, e->parent, al_reg_off[r] + SUB_DESC_UAV, D3D12_RESOURCE_STATE_COMMON, 128, duav)) {
			fails++;
			continue;
		}
		ok_ru = (ruav[0] == (m_r | 1u) && ruav[1] == (m_r | 2u) && ruav[2] == (m_r | 3u) && ruav[3] == (m_r | 4u));

		b_raw = (UINT *)(duav + 0x00u);
		b_st  = (UINT *)(duav + 0x10u);
		b_u32 = (UINT *)(duav + 0x20u);
		memcpy(b_f4, duav + 0x30u, 16);
		ok_du = (b_raw[0] == (m_d | 0x10u) && b_st[0] == (m_d | 0x20u) && b_st[3] == (m_d | 0x20u) + 3u &&
			 b_u32[0] == (m_d | 0x30u) && fabsf(b_f4[0] - 0.25f * (float)(r + 1u)) < 1e-4f);

		l_raw = (UINT *)(duav + 0x40u);
		l_st  = (UINT *)(duav + 0x50u);
		l_u32 = (UINT *)(duav + 0x60u);
		memcpy(l_f4, duav + 0x70u, 16);
		ok_bu = (l_raw[0] == m_b && l_st[0] == m_b + 1u && l_st[3] == m_b + 4u &&
			 l_u32[0] == m_b + 5u && fabsf(l_f4[1] - 0.25f) < 1e-4f && fabsf(l_f4[3] - 0.75f) < 1e-4f);

		printf("  [%s] uav_write(%s): root=%s(0x%x) desc=%s(0x%x,0x%x,0x%x,%.2f) bl=%s(0x%x,0x%x,0x%x,%.2f)\n",
		       (ok_ru && ok_du && ok_bu) ? "OK" : "DIFF",
		       al_reg_name[r],
		       ok_ru ? "ok" : "BAD", ruav[0],
		       ok_du ? "ok" : "BAD", b_raw[0], b_st[0], b_u32[0], b_f4[0],
		       ok_bu ? "ok" : "BAD", l_raw[0], l_st[0], l_u32[0], l_f4[1]);
		if (!ok_ru) fails++;
		if (!ok_du) fails++;
		if (!ok_bu) fails++;
	}

	return fails;
}

int wk_case_alias_256m_all(struct wk_ctx *c)
{
	struct al_env e;
	ID3D12Heap *heap = NULL;
	ID3D12Resource *alias_start = NULL, *alias_mid = NULL;
	ID3D12Resource *xfer_tmp = NULL;
	D3D12_CLEAR_VALUE cv = { DXGI_FORMAT_R8G8B8A8_UNORM, { .Color = { 0.06f, 0.06f, 0.06f, 1.0f } } };
	UINT *rgba = NULL;
	char path[MAX_PATH];
	UINT r;
	int fails = 0, err = 1;

	memset(&e, 0, sizeof(e));

	if (wk_make_rs_from_blob(c, wk_cs_alias_root_read, sizeof(wk_cs_alias_root_read), &e.cs_rs) ||
	    wk_make_rs_from_blob(c, wk_cs_alias_bl_srv, sizeof(wk_cs_alias_bl_srv), &e.bl_rs) ||
	    wk_make_rs_from_blob(c, wk_vs_alias_vb, sizeof(wk_vs_alias_vb), &e.gfx_rs) ||
	    wk_make_cs_pso(c, e.cs_rs, wk_cs_alias_root_read, sizeof(wk_cs_alias_root_read), &e.pso_root_rd) ||
	    wk_make_cs_pso(c, e.cs_rs, wk_cs_alias_root_write, sizeof(wk_cs_alias_root_write), &e.pso_root_wr) ||
	    wk_make_cs_pso(c, e.cs_rs, wk_cs_alias_desc_srv, sizeof(wk_cs_alias_desc_srv), &e.pso_desc_srv) ||
	    wk_make_cs_pso(c, e.cs_rs, wk_cs_alias_desc_uav, sizeof(wk_cs_alias_desc_uav), &e.pso_desc_uav) ||
	    wk_make_cs_pso(c, e.bl_rs, wk_cs_alias_bl_srv, sizeof(wk_cs_alias_bl_srv), &e.pso_bl_srv) ||
	    wk_make_cs_pso(c, e.bl_rs, wk_cs_alias_bl_uav, sizeof(wk_cs_alias_bl_uav), &e.pso_bl_uav) ||
	    wk_make_cs_pso(c, e.cs_rs, wk_cs_alias_ind_disp, sizeof(wk_cs_alias_ind_disp), &e.pso_ind_disp) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 128, TRUE, &e.heap) ||
	    wk_make_heap(c, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, FALSE, &e.rtv_h) ||
	    wk_buf(c, &wk_def_heap, 4096, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &e.out_buf) ||
	    wk_buf(c, &wk_def_heap, 256, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON, &xfer_tmp) ||
	    wk_tex2d(c, 64, 64, 1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
		     D3D12_RESOURCE_STATE_RENDER_TARGET, &cv, &e.rt))
		goto out;

	/* Graphics PSO with real IA vertex layout (POSITION + COLOR) */
	{
		static const D3D12_INPUT_ELEMENT_DESC il[2] = {
			{ "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0,  0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
			{ "COLOR",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0 },
		};
		D3D12_GRAPHICS_PIPELINE_STATE_DESC gd;

		memset(&gd, 0, sizeof(gd));
		gd.pRootSignature = e.gfx_rs;
		gd.VS.pShaderBytecode = wk_vs_alias_vb; gd.VS.BytecodeLength = sizeof(wk_vs_alias_vb);
		gd.PS.pShaderBytecode = wk_ps_alias_vb; gd.PS.BytecodeLength = sizeof(wk_ps_alias_vb);
		gd.InputLayout.pInputElementDescs = il;
		gd.InputLayout.NumElements = 2;
		gd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
		gd.SampleMask = UINT_MAX;
		gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
		gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
		gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
		gd.NumRenderTargets = 1;
		gd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
		gd.SampleDesc.Count = 1;
		WK_CHECK("CreateGraphicsPipelineState(alias_vb)",
			 ID3D12Device_CreateGraphicsPipelineState(c->dev, &gd, &IID_ID3D12PipelineState, (void **)&e.pso_gfx));
	}

	/* Command signatures for ExecuteIndirect DISPATCH and DRAW_INDEXED */
	{
		D3D12_INDIRECT_ARGUMENT_DESC arg;
		D3D12_COMMAND_SIGNATURE_DESC csd;

		memset(&arg, 0, sizeof(arg));
		memset(&csd, 0, sizeof(csd));
		arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
		csd.ByteStride = sizeof(D3D12_DISPATCH_ARGUMENTS);
		csd.NumArgumentDescs = 1;
		csd.pArgumentDescs = &arg;
		WK_CHECK("CreateCommandSignature(disp)",
			 ID3D12Device_CreateCommandSignature(c->dev, &csd, NULL, &IID_ID3D12CommandSignature, (void **)&e.csig_disp));

		arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
		csd.ByteStride = sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
		WK_CHECK("CreateCommandSignature(draw)",
			 ID3D12Device_CreateCommandSignature(c->dev, &csd, NULL, &IID_ID3D12CommandSignature, (void **)&e.csig_draw));
	}

	/* Copy queue + fence */
	{
		D3D12_COMMAND_QUEUE_DESC qd;

		memset(&qd, 0, sizeof(qd));
		qd.Type = D3D12_COMMAND_LIST_TYPE_COPY;
		WK_CHECK("CreateCommandQueue(COPY)",
			 ID3D12Device_CreateCommandQueue(c->dev, &qd, &IID_ID3D12CommandQueue, (void **)&e.copy_q));
		WK_CHECK("CreateFence(copy)",
			 ID3D12Device_CreateFence(c->dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&e.copy_f));
		e.copy_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
		if (!e.copy_ev)
			goto out;
	}

	ID3D12Device_CreateRenderTargetView(c->dev, e.rt, NULL, wk_cpu(e.rtv_h, c->inc_rtv, 0));

	/* Clear RT once at start */
	{
		ID3D12CommandAllocator *al = NULL;
		ID3D12GraphicsCommandList4 *cl = NULL;
		if (wk_alloc_list(c, &al, &cl))
			goto out;
		ID3D12GraphicsCommandList4_ClearRenderTargetView(cl, wk_cpu(e.rtv_h, c->inc_rtv, 0), cv.Color, 0, NULL);
		if (wk_run_list(c, cl, "al_clear_rt")) {
			WK_RELEASE(cl); WK_RELEASE(al);
			goto out;
		}
		WK_RELEASE(cl); WK_RELEASE(al);
	}

	/* Create 256 MiB DEFAULT buffer heap + 256 MiB placed parent buffer */
	{
		D3D12_HEAP_DESC hd;
		D3D12_RESOURCE_DESC rd;

		memset(&hd, 0, sizeof(hd));
		hd.SizeInBytes = AL_PARENT_SZ;
		hd.Properties = wk_def_heap;
		hd.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
		hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
		WK_CHECK("CreateHeap(256M)",
			 ID3D12Device_CreateHeap(c->dev, &hd, &IID_ID3D12Heap, (void **)&heap));

		memset(&rd, 0, sizeof(rd));
		rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		rd.Width = AL_PARENT_SZ;
		rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
		rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		WK_CHECK("CreatePlacedResource(parent_256M)",
			 ID3D12Device_CreatePlacedResource(c->dev, heap, 0, &rd, D3D12_RESOURCE_STATE_COMMON,
							   NULL, &IID_ID3D12Resource, (void **)&e.parent));
	}

	/* Step 1: Copy queue upload BEFORE either alias is created */
	for (r = 0; r < AL_NREG; r++) {
		UINT pat[4] = { 0xB0000000u | (r << 8) | 0u, 0xB0000000u | (r << 8) | 1u,
				0xB0000000u | (r << 8) | 2u, 0xB0000000u | (r << 8) | 3u };
		if (al_copyq_upload(c, &e, al_reg_off[r] + SUB_COPYQ_PRE, pat, sizeof(pat)))
			goto out;
	}

	/* Step 2: Create 64 KiB placed aliases at start (0) and middle (64 MiB) */
	{
		D3D12_RESOURCE_DESC rd;

		memset(&rd, 0, sizeof(rd));
		rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		rd.Width = AL_ALIAS_SZ;
		rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
		rd.SampleDesc.Count = 1; rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
		WK_CHECK("CreatePlacedResource(alias_start)",
			 ID3D12Device_CreatePlacedResource(c->dev, heap, 0, &rd, D3D12_RESOURCE_STATE_COMMON,
							   NULL, &IID_ID3D12Resource, (void **)&alias_start));
		WK_CHECK("CreatePlacedResource(alias_mid)",
			 ID3D12Device_CreatePlacedResource(c->dev, heap, AL_MID_OFF, &rd, D3D12_RESOURCE_STATE_COMMON,
							   NULL, &IID_ID3D12Resource, (void **)&alias_mid));
		printf("  VAs: parent=0x%llx (256M) alias_start=0x%llx (64K@0) alias_mid=0x%llx (64K@64M)\n",
		       (unsigned long long)ID3D12Resource_GetGPUVirtualAddress(e.parent),
		       (unsigned long long)ID3D12Resource_GetGPUVirtualAddress(alias_start),
		       (unsigned long long)ID3D12Resource_GetGPUVirtualAddress(alias_mid));
	}

	/* Step 3: Copy queue upload AFTER both aliases are created */
	for (r = 0; r < AL_NREG; r++) {
		UINT pat[4] = { 0xA0000000u | (r << 8) | 0u, 0xA0000000u | (r << 8) | 1u,
				0xA0000000u | (r << 8) | 2u, 0xA0000000u | (r << 8) | 3u };
		if (al_copyq_upload(c, &e, al_reg_off[r] + SUB_COPYQ_POST, pat, sizeof(pat)))
			goto out;
	}

	/* Step 4: Verify Copy queue before & after + DIRECT CopyBufferRegion src/dst across middle alias */
	{
		ID3D12CommandAllocator *al = NULL;
		ID3D12GraphicsCommandList4 *cl = NULL;

		if (wk_alloc_list(c, &al, &cl))
			goto out;
		/* parent(R1+PRE) -> xfer_tmp -> parent(R3+SUB_COPY_DIR) and parent(R3+POST) -> xfer_tmp -> parent(R4+SUB_COPY_DIR) */
		wk_barrier_tr(cl, e.parent, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
		wk_barrier_tr(cl, xfer_tmp, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
		ID3D12GraphicsCommandList4_CopyBufferRegion(cl, xfer_tmp, 0, e.parent, al_reg_off[1] + SUB_COPYQ_PRE, 16);
		ID3D12GraphicsCommandList4_CopyBufferRegion(cl, xfer_tmp, 16, e.parent, al_reg_off[3] + SUB_COPYQ_POST, 16);
		wk_barrier_tr(cl, e.parent, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
		wk_barrier_tr(cl, xfer_tmp, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
		ID3D12GraphicsCommandList4_CopyBufferRegion(cl, e.parent, al_reg_off[3] + SUB_COPY_DIR, xfer_tmp, 0, 16);
		ID3D12GraphicsCommandList4_CopyBufferRegion(cl, e.parent, al_reg_off[4] + SUB_COPY_DIR, xfer_tmp, 16, 16);
		wk_barrier_tr(cl, e.parent, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
		wk_barrier_tr(cl, xfer_tmp, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
		if (wk_run_list(c, cl, "al_copy_dir")) {
			WK_RELEASE(cl); WK_RELEASE(al);
			goto out;
		}
		WK_RELEASE(cl); WK_RELEASE(al);

		for (r = 0; r < AL_NREG; r++) {
			UINT pre[4] = { 0 }, post[4] = { 0 };
			bool ok_pre, ok_post;

			if (al_readback_region(c, e.parent, al_reg_off[r] + SUB_COPYQ_PRE, D3D12_RESOURCE_STATE_COMMON, 16, pre) ||
			    al_readback_region(c, e.parent, al_reg_off[r] + SUB_COPYQ_POST, D3D12_RESOURCE_STATE_COMMON, 16, post)) {
				fails++;
				continue;
			}
			ok_pre  = (pre[0]  == (0xB0000000u | (r << 8)) && pre[3]  == (0xB0000000u | (r << 8) | 3u));
			ok_post = (post[0] == (0xA0000000u | (r << 8)) && post[3] == (0xA0000000u | (r << 8) | 3u));
			printf("  [%s] copyq(%s): pre=%s(0x%08x) post=%s(0x%08x)\n",
			       (ok_pre && ok_post) ? "OK" : "DIFF",
			       al_reg_name[r], ok_pre ? "ok" : "BAD", pre[0], ok_post ? "ok" : "BAD", post[0]);
			if (!ok_pre) fails++;
			if (!ok_post) fails++;
		}
		{
			UINT d3[4] = { 0 }, d4[4] = { 0 };
			bool ok3, ok4;
			al_readback_region(c, e.parent, al_reg_off[3] + SUB_COPY_DIR, D3D12_RESOURCE_STATE_COMMON, 16, d3);
			al_readback_region(c, e.parent, al_reg_off[4] + SUB_COPY_DIR, D3D12_RESOURCE_STATE_COMMON, 16, d4);
			ok3 = (d3[0] == 0xB0000100u && d3[3] == 0xB0000103u);
			ok4 = (d4[0] == 0xA0000300u && d4[3] == 0xA0000303u);
			printf("  [%s] copy_direct_cross_alias: R1->R3=%s(0x%08x) R3->R4=%s(0x%08x)\n",
			       (ok3 && ok4) ? "OK" : "DIFF", ok3 ? "ok" : "BAD", d3[0], ok4 ? "ok" : "BAD", d4[0]);
			if (!ok3) fails++;
			if (!ok4) fails++;
		}
	}

	/* Step 5: Phase A (BOTH aliases alive) */
	fails += al_run_phase(c, &e, 0u, "ALIVE");

	/* Step 5b: Write via alias_start & alias_mid, aliasing barrier, read back via parent! */
	{
		UINT ap[8] = { 0xD1110001u, 0xD1110002u, 0xD1110003u, 0xD1110004u,
			       0xD2220001u, 0xD2220002u, 0xD2220003u, 0xD2220004u };
		UINT rb0[4] = { 0 }, rb2[4] = { 0 };
		ID3D12Resource *ap_up = NULL;
		ID3D12CommandAllocator *al = NULL;
		ID3D12GraphicsCommandList4 *cl = NULL;
		bool ok0, ok2;

		if (!wk_upload_buf(c, ap, sizeof(ap), &ap_up) && !wk_alloc_list(c, &al, &cl)) {
			wk_barrier_alias(cl, e.parent, alias_start);
			wk_barrier_alias(cl, e.parent, alias_mid);
			wk_barrier_tr(cl, alias_start, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
			wk_barrier_tr(cl, alias_mid, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
			ID3D12GraphicsCommandList4_CopyBufferRegion(cl, alias_start, 0x3800u, ap_up, 0, 16);
			ID3D12GraphicsCommandList4_CopyBufferRegion(cl, alias_mid, 0x3800u, ap_up, 16, 16);
			wk_barrier_tr(cl, alias_start, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
			wk_barrier_tr(cl, alias_mid, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
			wk_barrier_alias(cl, alias_start, e.parent);
			wk_barrier_alias(cl, alias_mid, e.parent);
			wk_run_list(c, cl, "al_alias_wr");
			al_readback_region(c, e.parent, al_reg_off[0] + 0x3800u, D3D12_RESOURCE_STATE_COMMON, 16, rb0);
			al_readback_region(c, e.parent, al_reg_off[2] + 0x3800u, D3D12_RESOURCE_STATE_COMMON, 16, rb2);
			ok0 = (rb0[0] == 0xD1110001u && rb0[3] == 0xD1110004u);
			ok2 = (rb2[0] == 0xD2220001u && rb2[3] == 0xD2220004u);
			printf("  [%s] alias_write_parent_read: start=%s(0x%08x) mid=%s(0x%08x)\n",
			       (ok0 && ok2) ? "OK" : "DIFF", ok0 ? "ok" : "BAD", rb0[0], ok2 ? "ok" : "BAD", rb2[0]);
			if (!ok0) fails++;
			if (!ok2) fails++;
		}
		WK_RELEASE(cl); WK_RELEASE(al); WK_RELEASE(ap_up);
	}

	/* Step 6: Release BOTH 64 KiB aliases while 256 MiB parent continues, then Copy queue upload + Phase B! */
	WK_RELEASE(alias_start);
	WK_RELEASE(alias_mid);
	for (r = 0; r < AL_NREG; r++) {
		UINT pat[4] = { 0xC0000000u | (r << 8) | 0u, 0xC0000000u | (r << 8) | 1u,
				0xC0000000u | (r << 8) | 2u, 0xC0000000u | (r << 8) | 3u };
		UINT rb[4] = { 0 };
		bool ok;

		if (al_copyq_upload(c, &e, al_reg_off[r] + SUB_COPYQ_POST, pat, sizeof(pat)) ||
		    al_readback_region(c, e.parent, al_reg_off[r] + SUB_COPYQ_POST, D3D12_RESOURCE_STATE_COMMON, 16, rb)) {
			fails++;
			continue;
		}
		ok = (rb[0] == pat[0] && rb[3] == pat[3]);
		printf("  [%s] copyq_after_release(%s): got=0x%08x exp=0x%08x\n",
		       ok ? "OK" : "DIFF", al_reg_name[r], rb[0], pat[0]);
		if (!ok) fails++;
	}

	fails += al_run_phase(c, &e, 1u, "AFTER_RELEASE");

	/* Read back 64x64 RT, save PPM, and check every rendered VBV & ExecuteIndirect(DRAW_INDEXED) tile */
	rgba = (UINT *)malloc(64u * 64u * 4u);
	if (!rgba || wk_readback_tex2d_rgba8(c, e.rt, D3D12_RESOURCE_STATE_RENDER_TARGET, 64, 64, rgba))
		goto out;
	wk_out_path(c, "alias_256m_all", "ppm", path, sizeof(path));
	wk_write_ppm(path, 64, 64, rgba);

	{
		static const char *const rnames[6] = {
			"ALIVE_vbv_whole", "ALIVE_vbv_subva", "ALIVE_ind_draw",
			"REL_vbv_whole",   "REL_vbv_subva",   "REL_ind_draw",
		};
		UINT row;

		for (row = 0; row < 6u; row++) {
			float tint = (row >= 3u) ? 0.80f : 1.00f;
			int row_bad = 0;

			for (r = 0; r < AL_NREG; r++) {
				UINT cx = 2u + r * 12u + 6u;
				UINT cy = row * 10u + 5u;
				UINT p = rgba[cy * 64u + cx];
				int gr = (int)(p & 0xFFu);
				int gg = (int)((p >> 8) & 0xFFu);
				int gb = (int)((p >> 16) & 0xFFu);
				int er = (int)(al_tile_rgb[r][0] * tint * 255.0f + 0.5f);
				int eg = (int)(al_tile_rgb[r][1] * tint * 255.0f + 0.5f);
				int eb = (int)(al_tile_rgb[r][2] * tint * 255.0f + 0.5f);
				if (abs(gr - er) > 6 || abs(gg - eg) > 6 || abs(gb - eb) > 6) {
					printf("  [DIFF] gfx_%s(%s): got=(%d,%d,%d) exp=(%d,%d,%d)\n",
					       rnames[row], al_reg_name[r], gr, gg, gb, er, eg, eb);
					row_bad++;
				}
			}
			if (row_bad == 0)
				printf("  [OK] gfx_%s: all 5 regions exact\n", rnames[row]);
			fails += row_bad;
		}
	}

	printf("  alias_256m_all total sub-failures: %d\n", fails);
	err = fails ? 1 : 0;
out:
	free(rgba);
	if (e.copy_ev) CloseHandle(e.copy_ev);
	WK_RELEASE(e.copy_f); WK_RELEASE(e.copy_q);
	WK_RELEASE(alias_mid); WK_RELEASE(alias_start); WK_RELEASE(e.parent); WK_RELEASE(heap);
	WK_RELEASE(xfer_tmp); WK_RELEASE(e.rt); WK_RELEASE(e.out_buf);
	WK_RELEASE(e.rtv_h); WK_RELEASE(e.heap); WK_RELEASE(e.csig_draw); WK_RELEASE(e.csig_disp);
	WK_RELEASE(e.pso_gfx); WK_RELEASE(e.pso_ind_disp);
	WK_RELEASE(e.pso_bl_uav); WK_RELEASE(e.pso_bl_srv);
	WK_RELEASE(e.pso_desc_uav); WK_RELEASE(e.pso_desc_srv);
	WK_RELEASE(e.pso_root_wr); WK_RELEASE(e.pso_root_rd);
	WK_RELEASE(e.gfx_rs); WK_RELEASE(e.bl_rs); WK_RELEASE(e.cs_rs);
	return err;
}
