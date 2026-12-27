// SPDX-License-Identifier: MIT
//
// d3d12rt: which ray generation shader runs is decided by a record in memory,
// at the moment of the launch. Four of an object's shaders draw a quarter of
// the picture each, so that a wrong or missing one shows. The same picture is
// drawn in four ways:
//   own    a record for each, with a barrier after each launch
//   beside the same without barriers
//   copied one record in GPU memory, copied anew in front of each launch
//   cpu    one record that the CPU changes between command lists
// 16 launches of 32 x 32 rays in all, with one ray each.

#include "d3d12rt.h"
#include "rt/rt_shaders.h"

enum { W = 64, H = 64, QUARTERS = 4 };
#define NOT_DRAWN 0x00345678u

struct records {
	struct rt_ctx *c;
	ID3D12RootSignature *rs;
	ID3D12StateObject *so;
	struct rt_as_buf tlas;
	ID3D12Resource *many, *live, *cpu, *ms, *hg, *in, *out, *clear;
	ID3D12CommandAllocator *alloc;
	ID3D12GraphicsCommandList4 *cl;
};

static void begin(struct records *r)
{
	const UINT consts[4] = { W, H, 0xFFu, 0 };

	ID3D12GraphicsCommandList4_SetPipelineState1(r->cl, r->so);
	ID3D12GraphicsCommandList4_SetComputeRootSignature(r->cl, r->rs);
	ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(r->cl, 0, ID3D12Resource_GetGPUVirtualAddress(r->tlas.buf));
	ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(r->cl, 1, ID3D12Resource_GetGPUVirtualAddress(r->out));
	ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(r->cl, 2, 4, consts, 0);
	ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(r->cl, 3, ID3D12Resource_GetGPUVirtualAddress(r->in));
}

static void launch(struct records *r, ID3D12Resource *record, UINT64 offset)
{
	D3D12_DISPATCH_RAYS_DESC d = {
		.RayGenerationShaderRecord = { ID3D12Resource_GetGPUVirtualAddress(record) + offset, RT_SBT_STRIDE },
		.MissShaderTable = { ID3D12Resource_GetGPUVirtualAddress(r->ms), RT_SBT_STRIDE, RT_SBT_STRIDE },
		.HitGroupTable = { ID3D12Resource_GetGPUVirtualAddress(r->hg), RT_SBT_STRIDE, RT_SBT_STRIDE },
		.Width = W / 2, .Height = H / 2, .Depth = 1,
	};

	ID3D12GraphicsCommandList4_DispatchRays(r->cl, &d);
}

static int reset(struct records *r)
{
	RT_CHECK("Reset", ID3D12CommandAllocator_Reset(r->alloc));
	RT_CHECK("Reset", ID3D12GraphicsCommandList4_Reset(r->cl, r->alloc, NULL));
	return 0;
}

// Before each picture nothing is drawn.
static int clear(struct records *r)
{
	if (reset(r))
		return 1;
	rt_transition(r->cl, r->out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
	ID3D12GraphicsCommandList4_CopyBufferRegion(r->cl, r->out, 0, r->clear, 0, W * H * 4);
	rt_transition(r->cl, r->out, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	return rt_run_list(r->c, r->cl, "rt_records clear");
}

static int draw(struct records *r, UINT way, UINT *px)
{
	static const char *const names[4] = { "own", "beside", "copied", "cpu" };
	void *from, *to;

	if (clear(r))
		return 1;
	if (way == 3) {
		RT_CHECK("Map", ID3D12Resource_Map(r->many, 0, NULL, &from));
		RT_CHECK("Map", ID3D12Resource_Map(r->cpu, 0, NULL, &to));
		for (UINT i = 0; i < QUARTERS; i++) {
			memcpy(to, (char *)from + i * RT_SBT_STRIDE, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
			if (reset(r))
				return 1;
			begin(r);
			launch(r, r->cpu, 0);
			if (rt_run_list(r->c, r->cl, names[way]))
				return 1;
		}
		ID3D12Resource_Unmap(r->cpu, 0, NULL);
		ID3D12Resource_Unmap(r->many, 0, NULL);
	} else {
		if (reset(r))
			return 1;
		begin(r);
		for (UINT i = 0; i < QUARTERS; i++) {
			if (way == 2) {
				rt_transition(r->cl, r->live, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
					      D3D12_RESOURCE_STATE_COPY_DEST);
				ID3D12GraphicsCommandList4_CopyBufferRegion(r->cl, r->live, 0, r->many,
									    i * RT_SBT_STRIDE, RT_SBT_STRIDE);
				rt_transition(r->cl, r->live, D3D12_RESOURCE_STATE_COPY_DEST,
					      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				launch(r, r->live, 0);
			} else {
				launch(r, r->many, i * RT_SBT_STRIDE);
			}
			if (way != 1)
				rt_uav_barrier(r->cl, r->out);
		}
		if (rt_run_list(r->c, r->cl, names[way]))
			return 1;
	}
	return rt_readback(r->c, r->out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, W * H * 4, px);
}

static int object(struct records *r, ID3D12StateObjectProperties **props)
{
	static const WCHAR *const names[] = {
		L"IndStage1RG_Top", L"IndStage1RG_Poison", L"IndStage2RG_Q0", L"IndStage2RG_Q1", L"IndStage2RG_Q2",
		L"IndStage2RG_Q3", L"IndStage2RG_Poison", L"IndMiss", L"IndCH",
	};
	D3D12_EXPORT_DESC exports[ARRAYSIZE(names)] = { 0 };

	for (UINT i = 0; i < ARRAYSIZE(names); i++)
		exports[i].Name = names[i];
	D3D12_DXIL_LIBRARY_DESC lib = { { rt_lib_review, sizeof(rt_lib_review) }, ARRAYSIZE(names), exports };
	D3D12_HIT_GROUP_DESC group = { L"Hit", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"IndCH", NULL };
	D3D12_RAYTRACING_SHADER_CONFIG sc = { 20, 8 };
	D3D12_RAYTRACING_PIPELINE_CONFIG pc = { 1 };
	D3D12_GLOBAL_ROOT_SIGNATURE global = { r->rs };
	D3D12_STATE_SUBOBJECT subs[] = {
		{ D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &lib },
		{ D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &group },
		{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &sc },
		{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pc },
		{ D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &global },
	};
	D3D12_STATE_OBJECT_DESC desc = { D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, ARRAYSIZE(subs), subs };

	RT_CHECK("CreateStateObject",
		 ID3D12Device5_CreateStateObject(r->c->dev5, &desc, &IID_ID3D12StateObject, (void **)&r->so));
	RT_CHECK("properties", ID3D12StateObject_QueryInterface(r->so, &IID_ID3D12StateObjectProperties, (void **)props));
	return 0;
}

int case_rt_records(struct rt_ctx *c)
{
	static const WCHAR *const quarters[QUARTERS] = {
		L"IndStage2RG_Q0", L"IndStage2RG_Q1", L"IndStage2RG_Q2", L"IndStage2RG_Q3",
	};
	static const WCHAR *const miss[1] = { L"IndMiss" }, *const hit[1] = { L"Hit" };
	static UINT px[4][W * H], fill[W * H], zero[W * H];
	struct records r = { .c = c };
	ID3D12StateObjectProperties *props = NULL;
	ID3D12Resource *vb = NULL, *inst = NULL;
	struct rt_as_buf blas = { 0 };
	UINT missing[4] = { 0 }, wrong[4] = { 0 };
	int rc = 1;

	if (!c->dev5) {
		printf("  FAIL: no DXR device\n");
		return 1;
	}
	for (UINT i = 0; i < W * H; i++)
		fill[i] = NOT_DRAWN;
	if (rt_make_review_rs(c, &r.rs) || object(&r, &props) ||
	    rt_build_blas_tri(c, rt_eng_quad, 6, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb, &blas) ||
	    rt_build_tlas_1(c, ID3D12Resource_GetGPUVirtualAddress(blas.buf), 1, 0xFF, 0,
			    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &inst, &r.tlas) ||
	    rt_fill_sbt(c, props, quarters, NULL, 0, QUARTERS, &r.many) ||
	    rt_fill_sbt(c, props, miss, NULL, 0, 1, &r.ms) || rt_fill_sbt(c, props, hit, NULL, 0, 1, &r.hg) ||
	    rt_buf(c, &rt_default_heap, RT_SBT_STRIDE, D3D12_RESOURCE_FLAG_NONE,
		   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &r.live) ||
	    rt_upload(c, zero, RT_SBT_STRIDE, &r.cpu) || rt_upload(c, fill, sizeof(fill), &r.clear) ||
	    rt_bench_upload_default(c, zero, sizeof(zero), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &r.in) ||
	    rt_buf(c, &rt_default_heap, sizeof(fill), D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &r.out) ||
	    rt_alloc_list(c, &r.alloc, &r.cl))
		goto out;
	RT_CHECK("Close", ID3D12GraphicsCommandList4_Close(r.cl));
	for (UINT way = 0; way < 4; way++) {
		if (draw(&r, way, px[way]))
			goto out;
		for (UINT i = 0; i < W * H; i++) {
			missing[way] += px[way][i] == NOT_DRAWN;
			wrong[way] += px[way][i] != px[0][i];
		}
	}
	UINT unique = rt_eng_count_uniq(px[0], W * H);
	bool ok = unique > 8 && SUCCEEDED(ID3D12Device_GetDeviceRemovedReason(c->dev));
	for (UINT way = 0; way < 4; way++)
		ok = ok && !missing[way] && !wrong[way];
	char sum[200];
	snprintf(sum, sizeof(sum), "not_drawn=%u,%u,%u,%u differ=%u,%u,%u unique=%u result=%s", missing[0], missing[1],
		 missing[2], missing[3], wrong[1], wrong[2], wrong[3], unique, ok ? "PASS" : "FAIL");
	rt_eng_save_out(c, "rt_records", W, H, px[2], sum);
	printf("  rt_records: %s\n", sum);
	rc = ok ? 0 : 1;
out:
	RT_RELEASE(r.cl); RT_RELEASE(r.alloc);
	RT_RELEASE(r.many); RT_RELEASE(r.live); RT_RELEASE(r.cpu); RT_RELEASE(r.ms); RT_RELEASE(r.hg);
	RT_RELEASE(r.in); RT_RELEASE(r.out); RT_RELEASE(r.clear);
	RT_RELEASE(inst); RT_RELEASE(vb); rt_free_as(&r.tlas); rt_free_as(&blas);
	RT_RELEASE(props); RT_RELEASE(r.so); RT_RELEASE(r.rs);
	return rc;
}
