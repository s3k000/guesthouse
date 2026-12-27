// SPDX-License-Identifier: MIT
//
// Engine-style DXR correctness cases for d3d12rt (part 1):
//   1. rt_add_mt:      AddToStateObject with 32 collections compiled on 4 threads
//   2. rt_sbt_rewrite: shader tables rewritten every frame across 8 frames
//   3. rt_big_heap:    shader-visible SRV descriptor heap with 500,000 entries

#include "d3d12rt.h"
#include "rt/rt_shaders.h"

const float rt_eng_quad[18] = {
	0.0f, 0.0f, 0.0f,  1.0f, 0.0f, 0.0f,  1.0f, 1.0f, 0.0f,
	0.0f, 0.0f, 0.0f,  1.0f, 1.0f, 0.0f,  0.0f, 1.0f, 0.0f,
};

static int cmp_u32_eng(const void *a, const void *b)
{
	UINT ua = *(const UINT *)a, ub = *(const UINT *)b;
	return (ua > ub) - (ua < ub);
}

UINT rt_eng_count_uniq(const UINT *px, UINT n)
{
	UINT *tmp = (UINT *)malloc((size_t)n * sizeof(UINT));
	if (!tmp || !n) { free(tmp); return 0; }
	memcpy(tmp, px, (size_t)n * sizeof(UINT));
	qsort(tmp, n, sizeof(UINT), cmp_u32_eng);
	UINT u = 1;
	for (UINT i = 1; i < n; i++)
		if (tmp[i] != tmp[i - 1]) u++;
	free(tmp);
	return u;
}

void rt_eng_save_out(struct rt_ctx *c, const char *name, UINT w, UINT h,
		     const UINT *px, const char *summary)
{
	char ppm[MAX_PATH], txt[MAX_PATH];
	rt_out_path(c, name, "ppm", ppm, sizeof(ppm));
	rt_out_path(c, name, "txt", txt, sizeof(txt));
	rt_write_ppm(ppm, w, h, px);
	FILE *f = fopen(txt, "w");
	if (f) {
		rt_print_env(&c->env, f);
		fprintf(f, "%s\n", summary);
		fclose(f);
	}
}

/* =========================================================================
 * 1. rt_add_mt: 4 worker threads compile 32 collections -> AddToStateObject
 * ========================================================================= */
#define ADD_MT_THREADS 4u
#define ADD_MT_PER_THR 8u
#define ADD_MT_TOTAL   (ADD_MT_THREADS * ADD_MT_PER_THR)

struct col_worker_args {
	ID3D12Device5 *dev5;
	ID3D12RootSignature *grs;
	ID3D12RootSignature *lrs;
	UINT start_idx;
	UINT count;
	ID3D12StateObject **cols;
	HRESULT hr;
};

static DWORD WINAPI compile_col_worker(LPVOID param)
{
	struct col_worker_args *a = (struct col_worker_args *)param;
	static const WCHAR *const src_ch[4] = {
		L"AddMtCH_0", L"AddMtCH_1", L"AddMtCH_2", L"AddMtCH_3"
	};

	a->hr = S_OK;
	for (UINT k = 0; k < a->count; k++) {
		UINT idx = a->start_idx + k;
		WCHAR ch_name[24], hg_name[24];
		swprintf(ch_name, 24, L"MatCH_%02u", idx);
		swprintf(hg_name, 24, L"ColHG_%02u", idx);

		D3D12_EXPORT_DESC exp = { ch_name, src_ch[idx & 3u], D3D12_EXPORT_FLAG_NONE };
		D3D12_DXIL_LIBRARY_DESC lib = { { rt_lib_engine, sizeof(rt_lib_engine) }, 1, &exp };
		D3D12_HIT_GROUP_DESC hg = { hg_name, D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, ch_name, NULL };
		D3D12_RAYTRACING_SHADER_CONFIG sc = { 20, 8 };
		D3D12_RAYTRACING_PIPELINE_CONFIG pc = { 1 };
		D3D12_GLOBAL_ROOT_SIGNATURE gsub = { a->grs };
		D3D12_LOCAL_ROOT_SIGNATURE lsub = { a->lrs };
		const WCHAR *assoc_exps[1] = { hg_name };

		D3D12_STATE_SUBOBJECT subs[7];
		memset(subs, 0, sizeof(subs));
		subs[0].Type = D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY; subs[0].pDesc = &lib;
		subs[1].Type = D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP; subs[1].pDesc = &hg;
		subs[2].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG; subs[2].pDesc = &sc;
		subs[3].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG; subs[3].pDesc = &pc;
		subs[4].Type = D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE; subs[4].pDesc = &gsub;
		subs[5].Type = D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE; subs[5].pDesc = &lsub;
		D3D12_SUBOBJECT_TO_EXPORTS_ASSOCIATION assoc = { &subs[5], 1, assoc_exps };
		subs[6].Type = D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION; subs[6].pDesc = &assoc;

		D3D12_STATE_OBJECT_DESC desc = { D3D12_STATE_OBJECT_TYPE_COLLECTION, 7, subs };
		HRESULT hr = ID3D12Device5_CreateStateObject(a->dev5, &desc, &IID_ID3D12StateObject,
							     (void **)&a->cols[idx]);
		if (FAILED(hr)) {
			a->hr = hr;
			return 1;
		}
	}
	return 0;
}

int case_rt_add_mt(struct rt_ctx *c)
{
	const UINT w = 160, h = 80, cols_n = 8, rows_n = 4;
	ID3D12Device7 *dev7 = NULL;
	ID3D12RootSignature *grs = NULL, *lrs = NULL;
	ID3D12StateObject *cols[ADD_MT_TOTAL];
	ID3D12StateObject *so_cur = NULL;
	ID3D12StateObjectProperties *props = NULL;
	ID3D12Resource *vb = NULL, *inst_buf = NULL, *rg = NULL, *ms = NULL, *hg = NULL;
	struct rt_as_buf blas = { 0 }, tlas = { 0 };
	UINT *px = (UINT *)calloc((size_t)w * h, sizeof(UINT));
	int rc = 1;

	memset(cols, 0, sizeof(cols));
	if (!px || !c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0)) {
		printf("  FAIL: DXR not supported\n");
		goto out;
	}
	if (FAILED(ID3D12Device_QueryInterface(c->dev, &IID_ID3D12Device7, (void **)&dev7))) {
		printf("  FAIL: ID3D12Device7 not available\n");
		goto out;
	}
	if (rt_make_global_rs(c, &grs))
		goto out;
	D3D12_ROOT_PARAMETER lp;
	memset(&lp, 0, sizeof(lp));
	lp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	lp.Constants.ShaderRegister = 1;
	lp.Constants.Num32BitValues = 4;
	if (rt_make_rs(c, &lp, 1, D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE, &lrs))
		goto out;

	/* Compile 32 collections concurrently on 4 Win32 threads */
	struct col_worker_args wa[ADD_MT_THREADS];
	HANDLE thrs[ADD_MT_THREADS];
	memset(thrs, 0, sizeof(thrs));
	double t0 = rt_now_ms();
	for (UINT t = 0; t < ADD_MT_THREADS; t++) {
		wa[t].dev5 = c->dev5;
		wa[t].grs = grs;
		wa[t].lrs = lrs;
		wa[t].start_idx = t * ADD_MT_PER_THR;
		wa[t].count = ADD_MT_PER_THR;
		wa[t].cols = cols;
		wa[t].hr = E_FAIL;
		thrs[t] = CreateThread(NULL, 0, compile_col_worker, &wa[t], 0, NULL);
		if (!thrs[t]) {
			printf("  FAIL: CreateThread(%u) failed\n", t);
			for (UINT j = 0; j < t; j++) { WaitForSingleObject(thrs[j], INFINITE); CloseHandle(thrs[j]); }
			goto out;
		}
	}
	WaitForMultipleObjects(ADD_MT_THREADS, thrs, TRUE, c->timeout_ms * 3u);
	for (UINT t = 0; t < ADD_MT_THREADS; t++) CloseHandle(thrs[t]);
	double t_col = rt_now_ms() - t0;
	for (UINT t = 0; t < ADD_MT_THREADS; t++) {
		if (FAILED(wa[t].hr)) {
			printf("  FAIL: thread %u collection compile hr=0x%08lx\n", t, (unsigned long)wa[t].hr);
			goto out;
		}
	}

	/* Build base RTPSO with RayGen + Miss (ALLOW_STATE_OBJECT_ADDITIONS), then grow via AddToStateObject */
	D3D12_EXPORT_DESC base_exps[2] = {
		{ L"AddMtRG", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"AddMtMiss", NULL, D3D12_EXPORT_FLAG_NONE },
	};
	D3D12_DXIL_LIBRARY_DESC base_lib = { { rt_lib_engine, sizeof(rt_lib_engine) }, 2, base_exps };
	D3D12_RAYTRACING_SHADER_CONFIG sc = { 20, 8 };
	D3D12_RAYTRACING_PIPELINE_CONFIG pc = { 1 };
	D3D12_GLOBAL_ROOT_SIGNATURE gsub = { grs };
	D3D12_STATE_OBJECT_CONFIG soc = { D3D12_STATE_OBJECT_FLAG_ALLOW_STATE_OBJECT_ADDITIONS };
	D3D12_STATE_SUBOBJECT bsubs[5] = {
		{ D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &base_lib },
		{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &sc },
		{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pc },
		{ D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &gsub },
		{ D3D12_STATE_SUBOBJECT_TYPE_STATE_OBJECT_CONFIG, &soc },
	};
	D3D12_STATE_OBJECT_DESC bdesc = { D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, 5, bsubs };
	HRESULT hr = ID3D12Device5_CreateStateObject(c->dev5, &bdesc, &IID_ID3D12StateObject, (void **)&so_cur);
	if (FAILED(hr)) {
		printf("  FAIL: CreateStateObject(base) hr=0x%08lx\n", (unsigned long)hr);
		goto out;
	}

	/* Step 1: Add collection 0 and snapshot original RG + HG0 shader identifiers */
	double t_add0 = rt_now_ms();
	{
		D3D12_EXISTING_COLLECTION_DESC ec0 = { cols[0], 0, NULL };
		D3D12_STATE_SUBOBJECT asubs[2] = {
			{ D3D12_STATE_SUBOBJECT_TYPE_STATE_OBJECT_CONFIG, &soc },
			{ D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION, &ec0 },
		};
		D3D12_STATE_OBJECT_DESC adesc = { D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, 2, asubs };
		ID3D12StateObject *so_next = NULL;
		hr = ID3D12Device7_AddToStateObject(dev7, &adesc, so_cur, &IID_ID3D12StateObject, (void **)&so_next);
		if (FAILED(hr)) {
			printf("  FAIL: AddToStateObject(col 0) hr=0x%08lx\n", (unsigned long)hr);
			goto out;
		}
		RT_RELEASE(so_cur);
		so_cur = so_next;
	}
	unsigned char orig_rg_id[32], orig_hg0_id[32];
	if (FAILED(ID3D12StateObject_QueryInterface(so_cur, &IID_ID3D12StateObjectProperties, (void **)&props)))
		goto out;
	void *p_rg = ID3D12StateObjectProperties_GetShaderIdentifier(props, L"AddMtRG");
	void *p_h0 = ID3D12StateObjectProperties_GetShaderIdentifier(props, L"ColHG_00");
	if (!p_rg || !p_h0) { printf("  FAIL: missing initial shader ids\n"); goto out; }
	memcpy(orig_rg_id, p_rg, 32);
	memcpy(orig_hg0_id, p_h0, 32);
	RT_RELEASE(props);

	/* Step 2: Incrementally grow with the remaining 31 collections in 4 batches */
	UINT next_c = 1;
	while (next_c < ADD_MT_TOTAL) {
		UINT batch = (next_c == 1) ? 7u : 8u;
		if (next_c + batch > ADD_MT_TOTAL) batch = ADD_MT_TOTAL - next_c;
		D3D12_EXISTING_COLLECTION_DESC ecs[8];
		D3D12_STATE_SUBOBJECT asubs[9];
		asubs[0].Type = D3D12_STATE_SUBOBJECT_TYPE_STATE_OBJECT_CONFIG;
		asubs[0].pDesc = &soc;
		for (UINT k = 0; k < batch; k++) {
			ecs[k].pExistingCollection = cols[next_c + k];
			ecs[k].NumExports = 0;
			ecs[k].pExports = NULL;
			asubs[1 + k].Type = D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION;
			asubs[1 + k].pDesc = &ecs[k];
		}
		D3D12_STATE_OBJECT_DESC adesc = { D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, 1 + batch, asubs };
		ID3D12StateObject *so_next = NULL;
		hr = ID3D12Device7_AddToStateObject(dev7, &adesc, so_cur, &IID_ID3D12StateObject, (void **)&so_next);
		if (FAILED(hr)) {
			printf("  FAIL: AddToStateObject(batch at %u) hr=0x%08lx\n", next_c, (unsigned long)hr);
			goto out;
		}
		RT_RELEASE(so_cur);
		so_cur = so_next;
		next_c += batch;
	}
	double t_add = rt_now_ms() - t_add0;

	if (FAILED(ID3D12StateObject_QueryInterface(so_cur, &IID_ID3D12StateObjectProperties, (void **)&props)))
		goto out;
	void *new_rg = ID3D12StateObjectProperties_GetShaderIdentifier(props, L"AddMtRG");
	void *new_h0 = ID3D12StateObjectProperties_GetShaderIdentifier(props, L"ColHG_00");
	if (!new_rg || !new_h0 || memcmp(orig_rg_id, new_rg, 32) != 0 || memcmp(orig_hg0_id, new_h0, 32) != 0) {
		printf("  FAIL: shader identifiers changed across AddToStateObject\n");
		goto out;
	}

	if (rt_build_blas_tri(c, rt_eng_quad, 6, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb, &blas))
		goto out;
	D3D12_RAYTRACING_INSTANCE_DESC insts[ADD_MT_TOTAL];
	memset(insts, 0, sizeof(insts));
	D3D12_GPU_VIRTUAL_ADDRESS bva = ID3D12Resource_GetGPUVirtualAddress(blas.buf);
	float cw = 1.92f / (float)cols_n, ch = 1.84f / (float)rows_n;
	WCHAR hg_names[ADD_MT_TOTAL][24];
	const WCHAR *hg_ptrs[ADD_MT_TOTAL];
	float lcols[ADD_MT_TOTAL][4];
	const void *lptrs[ADD_MT_TOTAL];

	for (UINT i = 0; i < ADD_MT_TOTAL; i++) {
		UINT gx = i % cols_n, gy = i / cols_n;
		rt_set_identity_3x4(insts[i].Transform);
		insts[i].Transform[0][0] = cw * 0.88f;
		insts[i].Transform[1][1] = ch * 0.88f;
		insts[i].Transform[0][3] = -0.96f + (float)gx * cw + cw * 0.06f;
		insts[i].Transform[1][3] = 0.92f - (float)(gy + 1) * ch + ch * 0.06f;
		insts[i].Transform[2][3] = 0.5f;
		insts[i].InstanceID = i;
		insts[i].InstanceMask = 0xFF;
		insts[i].InstanceContributionToHitGroupIndex = i;
		insts[i].AccelerationStructure = bva;

		swprintf(hg_names[i], 24, L"ColHG_%02u", i);
		hg_ptrs[i] = hg_names[i];
		lcols[i][0] = 0.20f + 0.78f * (float)gx / (float)(cols_n - 1);
		lcols[i][1] = 0.20f + 0.78f * (float)gy / (float)(rows_n - 1);
		lcols[i][2] = 0.22f + 0.70f * (float)((i * 19u) % 32u) / 31.0f;
		lcols[i][3] = 1.0f;
		lptrs[i] = lcols[i];
	}
	if (rt_build_tlas_n(c, insts, ADD_MT_TOTAL, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE,
			    &inst_buf, &tlas))
		goto out;

	const WCHAR *rg_n[1] = { L"AddMtRG" }, *ms_n[1] = { L"AddMtMiss" };
	if (rt_fill_sbt(c, props, rg_n, NULL, 0, 1, &rg) ||
	    rt_fill_sbt(c, props, ms_n, NULL, 0, 1, &ms) ||
	    rt_fill_sbt(c, props, hg_ptrs, lptrs, 16, ADD_MT_TOTAL, &hg))
		goto out;

	if (rt_dispatch_rays(c, so_cur, grs, ID3D12Resource_GetGPUVirtualAddress(tlas.buf),
			     rg, ms, 1, hg, ADD_MT_TOTAL, NULL, 0, w, h, 0xFF, 0, "rt_add_mt", px))
		goto out;

	UINT uniq = rt_eng_count_uniq(px, w * h);
	char sum[160];
	snprintf(sum, sizeof(sum), "threads=%u collections=%u ids_kept=1 col_ms=%.2f add_ms=%.2f unique_colors=%u",
		 ADD_MT_THREADS, ADD_MT_TOTAL, t_col, t_add, uniq);
	rt_eng_save_out(c, "rt_add_mt", w, h, px, sum);
	printf("  rt_add_mt: %s\n", sum);
	if (uniq < 48) {
		printf("  FAIL: expected >=48 distinct colors across 32 added hit groups, got %u\n", uniq);
		goto out;
	}
	rc = 0;
out:
	free(px);
	RT_RELEASE(hg); RT_RELEASE(ms); RT_RELEASE(rg);
	RT_RELEASE(props); RT_RELEASE(so_cur);
	for (UINT i = 0; i < ADD_MT_TOTAL; i++) RT_RELEASE(cols[i]);
	RT_RELEASE(lrs); RT_RELEASE(grs); RT_RELEASE(dev7);
	RT_RELEASE(inst_buf); RT_RELEASE(vb);
	rt_free_as(&tlas); rt_free_as(&blas);
	return rc;
}

/* =========================================================================
 * 2. rt_sbt_rewrite: rewrite SBT identifiers & local data every frame (8 fr)
 * ========================================================================= */
int case_rt_sbt_rewrite(struct rt_ctx *c)
{
	const UINT w = 128, h = 64, n_frames = 8, n_tiles = 4;
	ID3D12RootSignature *grs = NULL, *lrs = NULL;
	ID3D12StateObject *so = NULL;
	ID3D12StateObjectProperties *props = NULL;
	ID3D12Resource *vb = NULL, *inst_buf = NULL, *out_buf = NULL;
	ID3D12Resource *rg = NULL, *ms = NULL, *hg_ring = NULL;
	struct rt_as_buf blas = { 0 }, tlas = { 0 };
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	UINT *frame_px = (UINT *)calloc((size_t)w * h, sizeof(UINT));
	UINT *comp_px = (UINT *)calloc((size_t)w * h, sizeof(UINT));
	int rc = 1;

	if (!frame_px || !comp_px || !c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0)) {
		printf("  FAIL: DXR not supported\n");
		goto out;
	}
	if (rt_build_blas_tri(c, rt_eng_quad, 6, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb, &blas))
		goto out;

	D3D12_RAYTRACING_INSTANCE_DESC insts[4];
	memset(insts, 0, sizeof(insts));
	D3D12_GPU_VIRTUAL_ADDRESS bva = ID3D12Resource_GetGPUVirtualAddress(blas.buf);
	for (UINT i = 0; i < n_tiles; i++) {
		rt_set_identity_3x4(insts[i].Transform);
		insts[i].Transform[0][0] = 0.44f;
		insts[i].Transform[1][1] = 1.88f;
		insts[i].Transform[0][3] = -0.96f + (float)i * 0.49f;
		insts[i].Transform[1][3] = -0.94f;
		insts[i].Transform[2][3] = 0.5f;
		insts[i].InstanceID = i;
		insts[i].InstanceMask = 0xFF;
		insts[i].InstanceContributionToHitGroupIndex = i;
		insts[i].AccelerationStructure = bva;
	}
	if (rt_build_tlas_n(c, insts, n_tiles, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE,
			    &inst_buf, &tlas))
		goto out;

	if (rt_make_global_rs(c, &grs))
		goto out;
	D3D12_ROOT_PARAMETER lp;
	memset(&lp, 0, sizeof(lp));
	lp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	lp.Constants.ShaderRegister = 1;
	lp.Constants.Num32BitValues = 4;
	if (rt_make_rs(c, &lp, 1, D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE, &lrs))
		goto out;

	D3D12_EXPORT_DESC exps[6] = {
		{ L"AddMtRG", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"AddMtMiss", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"AddMtCH_0", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"AddMtCH_1", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"AddMtCH_2", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"AddMtCH_3", NULL, D3D12_EXPORT_FLAG_NONE },
	};
	D3D12_DXIL_LIBRARY_DESC lib = { { rt_lib_engine, sizeof(rt_lib_engine) }, 6, exps };
	D3D12_HIT_GROUP_DESC hgs[4] = {
		{ L"SbtHG0", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"AddMtCH_0", NULL },
		{ L"SbtHG1", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"AddMtCH_1", NULL },
		{ L"SbtHG2", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"AddMtCH_2", NULL },
		{ L"SbtHG3", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"AddMtCH_3", NULL },
	};
	D3D12_RAYTRACING_SHADER_CONFIG sc = { 20, 8 };
	D3D12_RAYTRACING_PIPELINE_CONFIG pc = { 1 };
	D3D12_GLOBAL_ROOT_SIGNATURE gsub = { grs };
	D3D12_LOCAL_ROOT_SIGNATURE lsub = { lrs };
	const WCHAR *hg_names[4] = { L"SbtHG0", L"SbtHG1", L"SbtHG2", L"SbtHG3" };
	D3D12_STATE_SUBOBJECT subs[10];
	memset(subs, 0, sizeof(subs));
	subs[0].Type = D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY; subs[0].pDesc = &lib;
	for (int i = 0; i < 4; i++) {
		subs[1 + i].Type = D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP;
		subs[1 + i].pDesc = &hgs[i];
	}
	subs[5].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG; subs[5].pDesc = &sc;
	subs[6].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG; subs[6].pDesc = &pc;
	subs[7].Type = D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE; subs[7].pDesc = &gsub;
	subs[8].Type = D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE; subs[8].pDesc = &lsub;
	D3D12_SUBOBJECT_TO_EXPORTS_ASSOCIATION assoc = { &subs[8], 4, hg_names };
	subs[9].Type = D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION; subs[9].pDesc = &assoc;

	D3D12_STATE_OBJECT_DESC desc = { D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, 10, subs };
	if (FAILED(ID3D12Device5_CreateStateObject(c->dev5, &desc, &IID_ID3D12StateObject, (void **)&so)) ||
	    FAILED(ID3D12StateObject_QueryInterface(so, &IID_ID3D12StateObjectProperties, (void **)&props)))
		goto out;

	const WCHAR *rg_n[1] = { L"AddMtRG" }, *ms_n[1] = { L"AddMtMiss" };
	if (rt_fill_sbt(c, props, rg_n, NULL, 0, 1, &rg) ||
	    rt_fill_sbt(c, props, ms_n, NULL, 0, 1, &ms) ||
	    rt_buf(c, &rt_upload_heap, n_tiles * RT_SBT_STRIDE, D3D12_RESOURCE_FLAG_NONE,
		   D3D12_RESOURCE_STATE_GENERIC_READ, &hg_ring) ||
	    rt_buf(c, &rt_default_heap, (UINT64)w * h * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &out_buf) ||
	    rt_alloc_list(c, &alloc, &cl))
		goto out;
	ID3D12GraphicsCommandList4_Close(cl);

	void *hg_ids[4];
	for (UINT i = 0; i < 4; i++) hg_ids[i] = ID3D12StateObjectProperties_GetShaderIdentifier(props, hg_names[i]);

	UINT band_h = h / n_frames;
	for (UINT fr = 0; fr < n_frames; fr++) {
		unsigned char *sbt_map = NULL;
		if (FAILED(ID3D12Resource_Map(hg_ring, 0, NULL, (void **)&sbt_map)))
			goto out;
		memset(sbt_map, 0, n_tiles * RT_SBT_STRIDE);
		for (UINT t = 0; t < n_tiles; t++) {
			UINT sh = (t + fr) & 3u;
			float col[4] = {
				0.20f + 0.75f * (float)((fr + t * 2u) % 8u) / 7.0f,
				0.20f + 0.75f * (float)((7u - fr + t) % 8u) / 7.0f,
				0.20f + 0.75f * (float)((fr * 3u + t) % 8u) / 7.0f,
				1.0f,
			};
			memcpy(sbt_map + t * RT_SBT_STRIDE, hg_ids[sh], 32);
			memcpy(sbt_map + t * RT_SBT_STRIDE + 32, col, 16);
		}
		ID3D12Resource_Unmap(hg_ring, 0, NULL);

		ID3D12CommandAllocator_Reset(alloc);
		ID3D12GraphicsCommandList4_Reset(cl, alloc, NULL);
		ID3D12GraphicsCommandList4_SetPipelineState1(cl, so);
		ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, grs);
		ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 0, ID3D12Resource_GetGPUVirtualAddress(tlas.buf));
		ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(out_buf));
		UINT cb[4] = { w, h, 0xFF, fr };
		ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 2, 4, cb, 0);

		D3D12_DISPATCH_RAYS_DESC dr;
		memset(&dr, 0, sizeof(dr));
		dr.RayGenerationShaderRecord.StartAddress = ID3D12Resource_GetGPUVirtualAddress(rg);
		dr.RayGenerationShaderRecord.SizeInBytes = RT_SBT_STRIDE;
		dr.MissShaderTable.StartAddress = ID3D12Resource_GetGPUVirtualAddress(ms);
		dr.MissShaderTable.SizeInBytes = RT_SBT_STRIDE;
		dr.MissShaderTable.StrideInBytes = RT_SBT_STRIDE;
		dr.HitGroupTable.StartAddress = ID3D12Resource_GetGPUVirtualAddress(hg_ring);
		dr.HitGroupTable.SizeInBytes = n_tiles * RT_SBT_STRIDE;
		dr.HitGroupTable.StrideInBytes = RT_SBT_STRIDE;
		dr.Width = w; dr.Height = h; dr.Depth = 1;

		ID3D12GraphicsCommandList4_DispatchRays(cl, &dr);
		rt_uav_barrier(cl, out_buf);
		if (rt_run_list(c, cl, "rt_sbt_rewrite") ||
		    rt_readback(c, out_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, (UINT64)w * h * 4, frame_px))
			goto out;

		UINT y0 = fr * band_h;
		memcpy(comp_px + (size_t)y0 * w, frame_px + (size_t)y0 * w, (size_t)band_h * w * sizeof(UINT));
	}

	UINT uniq = rt_eng_count_uniq(comp_px, w * h);
	char sum[128];
	snprintf(sum, sizeof(sum), "frames=%u sbt_rewrites=%u unique_colors=%u", n_frames, n_frames, uniq);
	rt_eng_save_out(c, "rt_sbt_rewrite", w, h, comp_px, sum);
	printf("  rt_sbt_rewrite: %s\n", sum);
	if (uniq < 24) {
		printf("  FAIL: SBT rewrite bands missing distinct colors (%u)\n", uniq);
		goto out;
	}
	rc = 0;
out:
	free(comp_px); free(frame_px);
	RT_RELEASE(cl); RT_RELEASE(alloc); RT_RELEASE(out_buf);
	RT_RELEASE(hg_ring); RT_RELEASE(ms); RT_RELEASE(rg);
	RT_RELEASE(props); RT_RELEASE(so); RT_RELEASE(lrs); RT_RELEASE(grs);
	RT_RELEASE(inst_buf); RT_RELEASE(vb);
	rt_free_as(&tlas); rt_free_as(&blas);
	return rc;
}

/* =========================================================================
 * 3. rt_big_heap: 500,000-entry shader-visible SRV descriptor heap
 * ========================================================================= */
#define BIG_HEAP_COUNT 500000u

static int make_solid_tex(struct rt_ctx *c, UINT r, UINT g, UINT b, ID3D12Resource **out)
{
	const UINT sz = 8, pitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
	unsigned char *buf = (unsigned char *)calloc(sz, pitch);
	ID3D12Resource *tex = NULL, *stg = NULL;
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	int rc = 1;

	if (!buf) return 1;
	for (UINT y = 0; y < sz; y++) {
		for (UINT x = 0; x < sz; x++) {
			unsigned char *p = buf + y * pitch + x * 4;
			bool chk = (((x >> 2) ^ (y >> 2)) & 1u) != 0;
			p[0] = (unsigned char)(chk ? r : (r * 2 / 3));
			p[1] = (unsigned char)(chk ? g : (g * 2 / 3));
			p[2] = (unsigned char)(chk ? b : (b * 2 / 3));
			p[3] = 255;
		}
	}
	D3D12_RESOURCE_DESC td;
	memset(&td, 0, sizeof(td));
	td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	td.Width = sz; td.Height = sz; td.DepthOrArraySize = 1; td.MipLevels = 1;
	td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
	if (FAILED(ID3D12Device_CreateCommittedResource(c->dev, &rt_default_heap, D3D12_HEAP_FLAG_NONE,
							&td, D3D12_RESOURCE_STATE_COPY_DEST, NULL,
							&IID_ID3D12Resource, (void **)&tex)) ||
	    rt_upload(c, buf, (UINT64)sz * pitch, &stg) ||
	    rt_alloc_list(c, &alloc, &cl))
		goto out;
	D3D12_TEXTURE_COPY_LOCATION dst = { 0 }, src = { 0 };
	dst.pResource = tex; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	src.pResource = stg; src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	src.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	src.PlacedFootprint.Footprint.Width = sz; src.PlacedFootprint.Footprint.Height = sz;
	src.PlacedFootprint.Footprint.Depth = 1; src.PlacedFootprint.Footprint.RowPitch = pitch;
	ID3D12GraphicsCommandList4_CopyTextureRegion(cl, &dst, 0, 0, 0, &src, NULL);
	rt_transition(cl, tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	if (rt_run_list(c, cl, "big_heap_tex"))
		goto out;
	*out = tex; tex = NULL; rc = 0;
out:
	free(buf);
	RT_RELEASE(cl); RT_RELEASE(alloc); RT_RELEASE(stg); RT_RELEASE(tex);
	return rc;
}

int case_rt_big_heap(struct rt_ctx *c)
{
	const UINT w = 128, h = 64;
	static const UINT heap_idx[16] = {
		0u, 1024u, 32768u, 65535u, 65536u, 131072u, 196608u, 262144u,
		327680u, 393216u, 458752u, 499995u, 499996u, 499997u, 499998u, 499999u,
	};
	ID3D12Resource *tex[16];
	ID3D12Resource *vb = NULL, *inst_buf = NULL, *lut_buf = NULL, *out_buf = NULL;
	ID3D12Resource *rg = NULL, *ms = NULL, *hg = NULL;
	struct rt_as_buf blas = { 0 }, tlas = { 0 };
	ID3D12DescriptorHeap *srv_heap = NULL, *samp_heap = NULL;
	ID3D12RootSignature *grs = NULL;
	ID3D12StateObject *so = NULL;
	ID3D12StateObjectProperties *props = NULL;
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	UINT *px = (UINT *)calloc((size_t)w * h, sizeof(UINT));
	int rc = 1;

	memset(tex, 0, sizeof(tex));
	if (!px || !c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0)) {
		printf("  FAIL: DXR not supported\n");
		goto out;
	}
	for (UINT i = 0; i < 16; i++) {
		UINT r = 45 + (i % 4u) * 65u;
		UINT g = 45 + (i / 4u) * 65u;
		UINT b = 230 - ((i * 37u) % 180u);
		if (make_solid_tex(c, r, g, b, &tex[i]))
			goto out;
	}
	if (rt_upload(c, heap_idx, sizeof(heap_idx), &lut_buf) ||
	    rt_build_blas_tri(c, rt_eng_quad, 6, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb, &blas))
		goto out;

	D3D12_RAYTRACING_INSTANCE_DESC insts[16];
	memset(insts, 0, sizeof(insts));
	D3D12_GPU_VIRTUAL_ADDRESS bva = ID3D12Resource_GetGPUVirtualAddress(blas.buf);
	for (UINT i = 0; i < 16; i++) {
		UINT gx = i % 8u, gy = i / 8u;
		rt_set_identity_3x4(insts[i].Transform);
		insts[i].Transform[0][0] = 0.21f;
		insts[i].Transform[1][1] = 0.84f;
		insts[i].Transform[0][3] = -0.94f + (float)gx * 0.24f;
		insts[i].Transform[1][3] = 0.90f - (float)(gy + 1) * 0.92f;
		insts[i].Transform[2][3] = 0.5f;
		insts[i].InstanceID = i;
		insts[i].InstanceMask = 0xFF;
		insts[i].AccelerationStructure = bva;
	}
	if (rt_build_tlas_n(c, insts, 16, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE,
			    &inst_buf, &tlas))
		goto out;

	D3D12_DESCRIPTOR_HEAP_DESC shd = {
		D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, BIG_HEAP_COUNT,
		D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0
	};
	D3D12_DESCRIPTOR_HEAP_DESC smd = {
		D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1,
		D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0
	};
	HRESULT hr = ID3D12Device_CreateDescriptorHeap(c->dev, &shd, &IID_ID3D12DescriptorHeap, (void **)&srv_heap);
	if (FAILED(hr)) {
		printf("  FAIL: CreateDescriptorHeap(%u) hr=0x%08lx\n", BIG_HEAP_COUNT, (unsigned long)hr);
		goto out;
	}
	if (FAILED(ID3D12Device_CreateDescriptorHeap(c->dev, &smd, &IID_ID3D12DescriptorHeap, (void **)&samp_heap)))
		goto out;

	D3D12_CPU_DESCRIPTOR_HANDLE srv_cpu = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(srv_heap);
	UINT srv_inc = ID3D12Device_GetDescriptorHandleIncrementSize(c->dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	for (UINT i = 0; i < 16; i++) {
		D3D12_SHADER_RESOURCE_VIEW_DESC sv;
		memset(&sv, 0, sizeof(sv));
		sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		sv.Texture2D.MipLevels = 1;
		D3D12_CPU_DESCRIPTOR_HANDLE dst = { srv_cpu.ptr + (SIZE_T)heap_idx[i] * srv_inc };
		ID3D12Device_CreateShaderResourceView(c->dev, tex[i], &sv, dst);
	}
	D3D12_SAMPLER_DESC sd;
	memset(&sd, 0, sizeof(sd));
	sd.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
	sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
	ID3D12Device_CreateSampler(c->dev, &sd, ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(samp_heap));

	D3D12_DESCRIPTOR_RANGE r_srv = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0, 1, 0 };
	D3D12_DESCRIPTOR_RANGE r_smp = { D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 0, 0, 0 };
	D3D12_ROOT_PARAMETER rp[6];
	memset(rp, 0, sizeof(rp));
	rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; rp[0].Descriptor.ShaderRegister = 0;
	rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; rp[1].Descriptor.ShaderRegister = 0;
	rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; rp[2].Constants.Num32BitValues = 4;
	rp[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	rp[3].DescriptorTable.NumDescriptorRanges = 1; rp[3].DescriptorTable.pDescriptorRanges = &r_srv;
	rp[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	rp[4].DescriptorTable.NumDescriptorRanges = 1; rp[4].DescriptorTable.pDescriptorRanges = &r_smp;
	rp[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; rp[5].Descriptor.ShaderRegister = 1;
	if (rt_make_rs(c, rp, 6, D3D12_ROOT_SIGNATURE_FLAG_NONE, &grs))
		goto out;

	D3D12_EXPORT_DESC exps[3] = {
		{ L"BigHeapRG", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"BigHeapMiss", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"BigHeapCH", NULL, D3D12_EXPORT_FLAG_NONE },
	};
	D3D12_DXIL_LIBRARY_DESC lib = { { rt_lib_bigheap, sizeof(rt_lib_bigheap) }, 3, exps };
	D3D12_HIT_GROUP_DESC hgd = { L"HitBigHeap", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"BigHeapCH", NULL };
	D3D12_RAYTRACING_SHADER_CONFIG sc = { 16, 8 };
	D3D12_RAYTRACING_PIPELINE_CONFIG pc = { 1 };
	D3D12_GLOBAL_ROOT_SIGNATURE gsub = { grs };
	D3D12_STATE_SUBOBJECT subs[5] = {
		{ D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &lib },
		{ D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &hgd },
		{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &sc },
		{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pc },
		{ D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &gsub },
	};
	D3D12_STATE_OBJECT_DESC desc = { D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, 5, subs };
	if (FAILED(ID3D12Device5_CreateStateObject(c->dev5, &desc, &IID_ID3D12StateObject, (void **)&so)) ||
	    FAILED(ID3D12StateObject_QueryInterface(so, &IID_ID3D12StateObjectProperties, (void **)&props)))
		goto out;
	const WCHAR *rg_n[1] = { L"BigHeapRG" }, *ms_n[1] = { L"BigHeapMiss" }, *hg_n[1] = { L"HitBigHeap" };
	if (rt_fill_sbt(c, props, rg_n, NULL, 0, 1, &rg) ||
	    rt_fill_sbt(c, props, ms_n, NULL, 0, 1, &ms) ||
	    rt_fill_sbt(c, props, hg_n, NULL, 0, 1, &hg) ||
	    rt_buf(c, &rt_default_heap, (UINT64)w * h * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &out_buf) ||
	    rt_alloc_list(c, &alloc, &cl))
		goto out;

	ID3D12DescriptorHeap *heaps[2] = { srv_heap, samp_heap };
	UINT cb[4] = { w, h, 0xFF, 0 };
	ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 2, heaps);
	ID3D12GraphicsCommandList4_SetPipelineState1(cl, so);
	ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, grs);
	ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 0, ID3D12Resource_GetGPUVirtualAddress(tlas.buf));
	ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(out_buf));
	ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 2, 4, cb, 0);
	ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 3, ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(srv_heap));
	ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 4, ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(samp_heap));
	ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 5, ID3D12Resource_GetGPUVirtualAddress(lut_buf));

	D3D12_DISPATCH_RAYS_DESC dr;
	memset(&dr, 0, sizeof(dr));
	dr.RayGenerationShaderRecord.StartAddress = ID3D12Resource_GetGPUVirtualAddress(rg);
	dr.RayGenerationShaderRecord.SizeInBytes = RT_SBT_STRIDE;
	dr.MissShaderTable.StartAddress = ID3D12Resource_GetGPUVirtualAddress(ms);
	dr.MissShaderTable.SizeInBytes = RT_SBT_STRIDE;
	dr.MissShaderTable.StrideInBytes = RT_SBT_STRIDE;
	dr.HitGroupTable.StartAddress = ID3D12Resource_GetGPUVirtualAddress(hg);
	dr.HitGroupTable.SizeInBytes = RT_SBT_STRIDE;
	dr.HitGroupTable.StrideInBytes = RT_SBT_STRIDE;
	dr.Width = w; dr.Height = h; dr.Depth = 1;
	ID3D12GraphicsCommandList4_DispatchRays(cl, &dr);
	rt_uav_barrier(cl, out_buf);
	if (rt_run_list(c, cl, "rt_big_heap") ||
	    rt_readback(c, out_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, (UINT64)w * h * 4, px))
		goto out;

	UINT uniq = rt_eng_count_uniq(px, w * h);
	char sum[128];
	snprintf(sum, sizeof(sum), "heap_entries=%u max_idx=%u unique_colors=%u",
		 BIG_HEAP_COUNT, heap_idx[15], uniq);
	rt_eng_save_out(c, "rt_big_heap", w, h, px, sum);
	printf("  rt_big_heap: %s\n", sum);
	if (uniq < 24) {
		printf("  FAIL: expected >=24 distinct colors from 500k SRV heap, got %u\n", uniq);
		goto out;
	}
	rc = 0;
out:
	free(px);
	RT_RELEASE(cl); RT_RELEASE(alloc); RT_RELEASE(out_buf);
	RT_RELEASE(hg); RT_RELEASE(ms); RT_RELEASE(rg);
	RT_RELEASE(props); RT_RELEASE(so); RT_RELEASE(grs);
	RT_RELEASE(samp_heap); RT_RELEASE(srv_heap);
	RT_RELEASE(lut_buf); RT_RELEASE(inst_buf); RT_RELEASE(vb);
	rt_free_as(&tlas); rt_free_as(&blas);
	for (UINT i = 0; i < 16; i++) RT_RELEASE(tex[i]);
	return rc;
}
