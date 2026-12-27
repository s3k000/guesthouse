// SPDX-License-Identifier: MIT
//
// Review-driven DXR correctness cases (part 3):
//   7. rt_many_hg_scale:  pipelines with 300 and 1000 hit groups x 4 TraceRay sites + 300 libraries:
//                         compile time, rendered correctness, and clean error (no crash / device loss)
//   8. rt_indirect_nested: 2-stage GPU-counted nested ExecuteIndirect(DispatchRays) in one CL

#include "d3d12rt.h"
#include "rt/rt_shaders.h"

/* =========================================================================
 * 7. rt_many_hg_scale: 300 & 1000 hit groups x 4 TraceRay sites + 300 libs
 * ========================================================================= */
static int build_scale_pso(struct rt_ctx *c, ID3D12RootSignature *grs, ID3D12RootSignature *lrs,
			   UINT n_hg, bool separate_libs, ID3D12StateObject **so_out,
			   double *ms_out, HRESULT *hr_out)
{
	*so_out = NULL;
	*ms_out = 0.0;
	*hr_out = E_FAIL;

	WCHAR (*ch_names)[24] = (WCHAR (*)[24])calloc(n_hg, sizeof(*ch_names));
	WCHAR (*hg_names)[24] = (WCHAR (*)[24])calloc(n_hg, sizeof(*hg_names));
	const WCHAR **assoc_names = (const WCHAR **)calloc(n_hg, sizeof(*assoc_names));
	D3D12_EXPORT_DESC *exps = (D3D12_EXPORT_DESC *)calloc(n_hg + 2u, sizeof(*exps));
	D3D12_DXIL_LIBRARY_DESC *libs = (D3D12_DXIL_LIBRARY_DESC *)calloc(separate_libs ? (n_hg + 1u) : 1u, sizeof(*libs));
	D3D12_HIT_GROUP_DESC *hgs = (D3D12_HIT_GROUP_DESC *)calloc(n_hg, sizeof(*hgs));
	UINT n_libs = separate_libs ? (n_hg + 1u) : 1u;
	UINT n_subs = n_libs + n_hg + 5u;
	D3D12_STATE_SUBOBJECT *subs = (D3D12_STATE_SUBOBJECT *)calloc(n_subs, sizeof(*subs));

	if (!ch_names || !hg_names || !assoc_names || !exps || !libs || !hgs || !subs) {
		free(subs); free(hgs); free(libs); free(exps);
		free(assoc_names); free(hg_names); free(ch_names);
		return 1;
	}

	exps[0].Name = L"ScaleRG";
	exps[1].Name = L"ScaleMiss";
	for (UINT i = 0; i < n_hg; i++) {
		swprintf(ch_names[i], 24, L"ScaleCH_%04u", i);
		swprintf(hg_names[i], 24, L"ScaleHG_%04u", i);
		assoc_names[i] = hg_names[i];
		exps[2u + i].Name = ch_names[i];
		exps[2u + i].ExportToRename = L"ScaleCH";
		hgs[i].HitGroupExport = hg_names[i];
		hgs[i].Type = D3D12_HIT_GROUP_TYPE_TRIANGLES;
		hgs[i].ClosestHitShaderImport = ch_names[i];
	}

	UINT si = 0;
	if (!separate_libs) {
		libs[0].DXILLibrary.pShaderBytecode = rt_lib_review;
		libs[0].DXILLibrary.BytecodeLength = sizeof(rt_lib_review);
		libs[0].NumExports = n_hg + 2u;
		libs[0].pExports = exps;
		subs[si].Type = D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY;
		subs[si++].pDesc = &libs[0];
	} else {
		libs[0].DXILLibrary.pShaderBytecode = rt_lib_review;
		libs[0].DXILLibrary.BytecodeLength = sizeof(rt_lib_review);
		libs[0].NumExports = 2u;
		libs[0].pExports = exps;
		subs[si].Type = D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY;
		subs[si++].pDesc = &libs[0];
		for (UINT i = 0; i < n_hg; i++) {
			libs[1u + i].DXILLibrary.pShaderBytecode = rt_lib_review;
			libs[1u + i].DXILLibrary.BytecodeLength = sizeof(rt_lib_review);
			libs[1u + i].NumExports = 1u;
			libs[1u + i].pExports = &exps[2u + i];
			subs[si].Type = D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY;
			subs[si++].pDesc = &libs[1u + i];
		}
	}
	for (UINT i = 0; i < n_hg; i++) {
		subs[si].Type = D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP;
		subs[si++].pDesc = &hgs[i];
	}
	D3D12_RAYTRACING_SHADER_CONFIG sc = { 20, 8 };
	D3D12_RAYTRACING_PIPELINE_CONFIG pc = { 1 };
	D3D12_GLOBAL_ROOT_SIGNATURE gsub = { grs };
	D3D12_LOCAL_ROOT_SIGNATURE lsub = { lrs };
	UINT lsub_idx = si;
	subs[si].Type = D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE; subs[si++].pDesc = &lsub;
	D3D12_SUBOBJECT_TO_EXPORTS_ASSOCIATION assoc = { &subs[lsub_idx], n_hg, assoc_names };
	subs[si].Type = D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION; subs[si++].pDesc = &assoc;
	subs[si].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG; subs[si++].pDesc = &sc;
	subs[si].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG; subs[si++].pDesc = &pc;
	subs[si].Type = D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE; subs[si++].pDesc = &gsub;

	D3D12_STATE_OBJECT_DESC desc = { D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, si, subs };
	double t0 = rt_now_ms();
	*hr_out = ID3D12Device5_CreateStateObject(c->dev5, &desc, &IID_ID3D12StateObject, (void **)so_out);
	*ms_out = rt_now_ms() - t0;

	free(subs); free(hgs); free(libs); free(exps);
	free(assoc_names); free(hg_names); free(ch_names);
	return SUCCEEDED(*hr_out) ? 0 : 1;
}

static int dispatch_scale_grid(struct rt_ctx *c, ID3D12StateObject *so, ID3D12RootSignature *grs,
			       D3D12_GPU_VIRTUAL_ADDRESS blas_va, UINT n_hg, UINT cols, UINT rows,
			       UINT w, UINT h, UINT *px_out, UINT *uniq_out)
{
	ID3D12StateObjectProperties *props = NULL;
	ID3D12Resource *inst_buf = NULL, *dummy_in = NULL, *out_buf = NULL;
	ID3D12Resource *rg = NULL, *ms = NULL, *hg = NULL;
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	struct rt_as_buf tlas = { 0 };
	UINT n_inst = cols * rows;
	D3D12_RAYTRACING_INSTANCE_DESC *insts = (D3D12_RAYTRACING_INSTANCE_DESC *)calloc(n_inst, sizeof(*insts));
	WCHAR (*hg_names)[24] = (WCHAR (*)[24])calloc(n_hg, sizeof(*hg_names));
	const WCHAR **hg_ptrs = (const WCHAR **)calloc(n_hg, sizeof(*hg_ptrs));
	float (*lcols)[4] = (float (*)[4])calloc(n_hg, sizeof(*lcols));
	const void **lptrs = (const void **)calloc(n_hg, sizeof(*lptrs));
	int rc = 1;

	*uniq_out = 0;
	if (!insts || !hg_names || !hg_ptrs || !lcols || !lptrs)
		goto out;
	if (FAILED(ID3D12StateObject_QueryInterface(so, &IID_ID3D12StateObjectProperties, (void **)&props)))
		goto out;

	for (UINT i = 0; i < n_hg; i++) {
		swprintf(hg_names[i], 24, L"ScaleHG_%04u", i);
		hg_ptrs[i] = hg_names[i];
		lcols[i][0] = 0.16f + 0.80f * (float)((i * 37u) % 251u) / 250.0f;
		lcols[i][1] = 0.16f + 0.80f * (float)((i * 73u + 19u) % 251u) / 250.0f;
		lcols[i][2] = 0.16f + 0.80f * (float)((i * 131u + 53u) % 251u) / 250.0f;
		lcols[i][3] = 1.0f;
		lptrs[i] = lcols[i];
	}
	float cw = 1.92f / (float)cols, ch = 1.88f / (float)rows;
	for (UINT i = 0; i < n_inst; i++) {
		UINT gx = i % cols, gy = i / cols;
		UINT hg_idx = (n_inst == n_hg) ? i : (i * (n_hg - 1u)) / (n_inst - 1u);
		rt_set_identity_3x4(insts[i].Transform);
		insts[i].Transform[0][0] = cw * 0.86f;
		insts[i].Transform[1][1] = ch * 0.86f;
		insts[i].Transform[0][3] = -0.96f + (float)gx * cw + cw * 0.07f;
		insts[i].Transform[1][3] = 0.94f - (float)(gy + 1u) * ch + ch * 0.07f;
		insts[i].Transform[2][3] = 0.5f;
		insts[i].InstanceID = hg_idx;
		insts[i].InstanceMask = 0xFF;
		insts[i].InstanceContributionToHitGroupIndex = hg_idx;
		insts[i].AccelerationStructure = blas_va;
	}
	const WCHAR *rg_n[1] = { L"ScaleRG" }, *ms_n[1] = { L"ScaleMiss" };
	UINT zero4[4] = { 0, 0, 0, 0 };
	if (rt_build_tlas_n(c, insts, n_inst, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &inst_buf, &tlas) ||
	    rt_fill_sbt(c, props, rg_n, NULL, 0, 1, &rg) ||
	    rt_fill_sbt(c, props, ms_n, NULL, 0, 1, &ms) ||
	    rt_fill_sbt(c, props, hg_ptrs, lptrs, 16, n_hg, &hg) ||
	    rt_bench_upload_default(c, zero4, sizeof(zero4), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &dummy_in) ||
	    rt_buf(c, &rt_default_heap, (UINT64)w * h * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &out_buf) ||
	    rt_alloc_list(c, &alloc, &cl))
		goto out;

	UINT consts[4] = { w, h, 0xFFu, 0u };
	ID3D12GraphicsCommandList4_SetPipelineState1(cl, so);
	ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, grs);
	ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 0, ID3D12Resource_GetGPUVirtualAddress(tlas.buf));
	ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(out_buf));
	ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 2, 4, consts, 0);
	ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 3, ID3D12Resource_GetGPUVirtualAddress(dummy_in));

	D3D12_DISPATCH_RAYS_DESC dr;
	memset(&dr, 0, sizeof(dr));
	dr.RayGenerationShaderRecord.StartAddress = ID3D12Resource_GetGPUVirtualAddress(rg);
	dr.RayGenerationShaderRecord.SizeInBytes = RT_SBT_STRIDE;
	dr.MissShaderTable.StartAddress = ID3D12Resource_GetGPUVirtualAddress(ms);
	dr.MissShaderTable.SizeInBytes = RT_SBT_STRIDE; dr.MissShaderTable.StrideInBytes = RT_SBT_STRIDE;
	dr.HitGroupTable.StartAddress = ID3D12Resource_GetGPUVirtualAddress(hg);
	dr.HitGroupTable.SizeInBytes = (UINT64)n_hg * RT_SBT_STRIDE; dr.HitGroupTable.StrideInBytes = RT_SBT_STRIDE;
	dr.Width = w; dr.Height = h; dr.Depth = 1;
	ID3D12GraphicsCommandList4_DispatchRays(cl, &dr);
	rt_uav_barrier(cl, out_buf);
	if (rt_run_list(c, cl, "rt_many_hg_scale") ||
	    rt_readback(c, out_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, (UINT64)w * h * 4, px_out))
		goto out;

	*uniq_out = rt_eng_count_uniq(px_out, w * h);
	rc = 0;
out:
	RT_RELEASE(cl); RT_RELEASE(alloc);
	RT_RELEASE(out_buf); RT_RELEASE(dummy_in);
	RT_RELEASE(hg); RT_RELEASE(ms); RT_RELEASE(rg);
	RT_RELEASE(inst_buf); rt_free_as(&tlas);
	RT_RELEASE(props);
	free(lptrs); free(lcols); free(hg_ptrs); free(hg_names); free(insts);
	return rc;
}

int case_rt_many_hg_scale(struct rt_ctx *c)
{
	const UINT w = 160, h = 120;
	ID3D12RootSignature *grs = NULL, *lrs = NULL;
	ID3D12StateObject *so300 = NULL, *so1000 = NULL, *so300l = NULL;
	ID3D12Resource *vb = NULL;
	struct rt_as_buf blas = { 0 };
	UINT *px300 = (UINT *)calloc((size_t)w * h, sizeof(UINT));
	UINT *px1000 = (UINT *)calloc(64u * 64u, sizeof(UINT));
	int rc = 1;

	if (!px300 || !px1000 || !c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0)) {
		printf("  FAIL: DXR 1.0 required\n");
		goto out;
	}
	D3D12_ROOT_PARAMETER lp;
	memset(&lp, 0, sizeof(lp));
	lp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	lp.Constants.ShaderRegister = 1; lp.Constants.Num32BitValues = 4;
	if (rt_make_review_rs(c, &grs) ||
	    rt_make_rs(c, &lp, 1, D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE, &lrs) ||
	    rt_build_blas_tri(c, rt_eng_quad, 6, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb, &blas))
		goto out;

	D3D12_GPU_VIRTUAL_ADDRESS bva = ID3D12Resource_GetGPUVirtualAddress(blas.buf);
	double ms300 = 0.0, ms1000 = 0.0, ms300l = 0.0;
	double dms300 = 0.0, dms1000 = 0.0;
	HRESULT hr300 = E_FAIL, hr1000 = E_FAIL, hr300l = E_FAIL;
	UINT uniq300 = 0, uniq1000 = 0;

	/* 1. 300 hit groups x 4 TraceRay sites (single library, 300 exports) */
	if (build_scale_pso(c, grs, lrs, 300u, false, &so300, &ms300, &hr300) == 0) {
		double t0 = rt_now_ms();
		dispatch_scale_grid(c, so300, grs, bva, 300u, 20u, 15u, w, h, px300, &uniq300);
		dms300 = rt_now_ms() - t0;
	}
	RT_RELEASE(so300);

	/* 2. 1000 hit groups x 4 TraceRay sites (single library, 1000 exports) */
	if (ID3D12Device_GetDeviceRemovedReason(c->dev) == S_OK &&
	    build_scale_pso(c, grs, lrs, 1000u, false, &so1000, &ms1000, &hr1000) == 0) {
		double t0 = rt_now_ms();
		dispatch_scale_grid(c, so1000, grs, bva, 1000u, 8u, 8u, 64u, 64u, px1000, &uniq1000);
		dms1000 = rt_now_ms() - t0;
	}
	RT_RELEASE(so1000);

	/* 3. 300 separate DXIL_LIBRARY subobjects (tests 256-library cap cleanly) */
	if (ID3D12Device_GetDeviceRemovedReason(c->dev) == S_OK)
		build_scale_pso(c, grs, lrs, 300u, true, &so300l, &ms300l, &hr300l);
	RT_RELEASE(so300l);

	HRESULT dev_rem = ID3D12Device_GetDeviceRemovedReason(c->dev);
	bool ok = (SUCCEEDED(hr300) && uniq300 >= 250 &&
		   SUCCEEDED(hr1000) && uniq1000 >= 55 &&
		   SUCCEEDED(hr300l) && dev_rem == S_OK);
	char sum[320];
	snprintf(sum, sizeof(sum),
		 "hg300(hr=0x%08lx pso=%.1fms disp=%.1fms uniq=%u) hg1000(hr=0x%08lx pso=%.1fms disp=%.1fms uniq=%u) libs300(hr=0x%08lx pso=%.1fms) dev_rem=0x%08lx result=%s",
		 (unsigned long)hr300, ms300, dms300, uniq300,
		 (unsigned long)hr1000, ms1000, dms1000, uniq1000,
		 (unsigned long)hr300l, ms300l, (unsigned long)dev_rem,
		 ok ? "PASS" : "FAIL");
	if (SUCCEEDED(hr300))
		rt_eng_save_out(c, "rt_many_hg_scale", w, h, px300, sum);
	else {
		char txt[MAX_PATH];
		rt_out_path(c, "rt_many_hg_scale", "txt", txt, sizeof(txt));
		FILE *f = fopen(txt, "w");
		if (f) { rt_print_env(&c->env, f); fprintf(f, "%s\n", sum); fclose(f); }
	}
	printf("  rt_many_hg_scale: %s\n", sum);
	rc = ok ? 0 : 1;
out:
	RT_RELEASE(vb); rt_free_as(&blas);
	RT_RELEASE(lrs); RT_RELEASE(grs);
	free(px1000); free(px300);
	return rc;
}

/* =========================================================================
 * 8. rt_indirect_nested: 2-stage GPU-counted nested ExecuteIndirect(DispatchRays)
 * ========================================================================= */
struct ind_gen_cb {
	UINT rg_lo, rg_hi;
	UINT ms_lo, ms_hi;
	UINT hg_lo, hg_hi;
	UINT pad0, pad1;   /* HLSL cbuffer aligns uint4 gDims to 16-byte boundary (offset 32) */
	UINT dims[4];      /* w, h, sbt_stride, arg_stride */
	UINT sizes[4];     /* ms_size, hg_size, 0, 0 */
	UINT pad_tail[48]; /* pad CBV to 256 bytes */
};

int case_rt_indirect_nested(struct rt_ctx *c)
{
	_Static_assert(sizeof(D3D12_DISPATCH_RAYS_DESC) == 104, "D3D12_DISPATCH_RAYS_DESC layout check");
	const UINT w = 64, h = 64, arg_stride = 112;
	ID3D12RootSignature *rt_rs = NULL, *gen_rs = NULL;
	ID3D12StateObject *so = NULL;
	ID3D12StateObjectProperties *props = NULL;
	ID3D12PipelineState *pso_gen1 = NULL, *pso_gen2 = NULL;
	ID3D12CommandSignature *csig = NULL;
	ID3D12Resource *vb = NULL, *inst_buf = NULL, *dummy_in = NULL;
	ID3D12Resource *rg_s1 = NULL, *rg_s2 = NULL, *ms = NULL, *hg = NULL;
	ID3D12Resource *cb_gen1 = NULL, *cb_gen2 = NULL;
	ID3D12Resource *arg1 = NULL, *cnt1 = NULL, *arg2 = NULL, *cnt2 = NULL;
	ID3D12Resource *mid_buf = NULL, *out_buf = NULL;
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	struct rt_as_buf blas = { 0 }, tlas = { 0 };
	UINT *px = (UINT *)calloc((size_t)w * h, sizeof(UINT));
	int rc = 1;

	if (!px || !c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_1)) {
		printf("  FAIL: DXR 1.1 required for ExecuteIndirect(DispatchRays)\n");
		goto out;
	}
	if (rt_make_review_rs(c, &rt_rs))
		goto out;

	D3D12_ROOT_PARAMETER gp[4];
	memset(gp, 0, sizeof(gp));
	gp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; gp[0].Descriptor.ShaderRegister = 0;
	gp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; gp[1].Descriptor.ShaderRegister = 0;
	gp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; gp[2].Descriptor.ShaderRegister = 0;
	gp[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; gp[3].Descriptor.ShaderRegister = 1;
	if (rt_make_rs(c, gp, 4, D3D12_ROOT_SIGNATURE_FLAG_NONE, &gen_rs))
		goto out;

	D3D12_COMPUTE_PIPELINE_STATE_DESC cpd;
	memset(&cpd, 0, sizeof(cpd));
	cpd.pRootSignature = gen_rs;
	cpd.CS.pShaderBytecode = rt_cs_ind_gen1; cpd.CS.BytecodeLength = sizeof(rt_cs_ind_gen1);
	if (FAILED(ID3D12Device_CreateComputePipelineState(c->dev, &cpd, &IID_ID3D12PipelineState, (void **)&pso_gen1)))
		goto out;
	cpd.CS.pShaderBytecode = rt_cs_ind_gen2; cpd.CS.BytecodeLength = sizeof(rt_cs_ind_gen2);
	if (FAILED(ID3D12Device_CreateComputePipelineState(c->dev, &cpd, &IID_ID3D12PipelineState, (void **)&pso_gen2)))
		goto out;

	static const WCHAR *const exp_n[10] = {
		L"IndStage1RG_Top", L"IndStage1RG_Bot", L"IndStage1RG_Poison",
		L"IndStage2RG_Q0", L"IndStage2RG_Q1", L"IndStage2RG_Q2", L"IndStage2RG_Q3",
		L"IndStage2RG_Poison", L"IndMiss", L"IndCH",
	};
	D3D12_EXPORT_DESC exps[10];
	memset(exps, 0, sizeof(exps));
	for (int i = 0; i < 10; i++) exps[i].Name = exp_n[i];
	D3D12_DXIL_LIBRARY_DESC lib = { { rt_lib_review, sizeof(rt_lib_review) }, 10, exps };
	D3D12_HIT_GROUP_DESC h0 = { L"HitInd", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"IndCH", NULL };
	D3D12_RAYTRACING_SHADER_CONFIG sc = { 20, 8 };
	D3D12_RAYTRACING_PIPELINE_CONFIG pc = { 1 };
	D3D12_GLOBAL_ROOT_SIGNATURE gsub = { rt_rs };
	D3D12_STATE_SUBOBJECT subs[5] = {
		{ D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &lib },
		{ D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &h0 },
		{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &sc },
		{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pc },
		{ D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &gsub },
	};
	D3D12_STATE_OBJECT_DESC desc = { D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, 5, subs };
	if (FAILED(ID3D12Device5_CreateStateObject(c->dev5, &desc, &IID_ID3D12StateObject, (void **)&so)) ||
	    FAILED(ID3D12StateObject_QueryInterface(so, &IID_ID3D12StateObjectProperties, (void **)&props)))
		goto out;

	D3D12_INDIRECT_ARGUMENT_DESC iarg;
	memset(&iarg, 0, sizeof(iarg));
	iarg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS;
	D3D12_COMMAND_SIGNATURE_DESC csd;
	memset(&csd, 0, sizeof(csd));
	csd.ByteStride = arg_stride;
	csd.NumArgumentDescs = 1;
	csd.pArgumentDescs = &iarg;
	if (FAILED(ID3D12Device_CreateCommandSignature(c->dev, &csd, NULL, &IID_ID3D12CommandSignature, (void **)&csig)))
		goto out;

	if (rt_build_blas_tri(c, rt_eng_quad, 6, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb, &blas))
		goto out;
	D3D12_RAYTRACING_INSTANCE_DESC insts[4];
	memset(insts, 0, sizeof(insts));
	D3D12_GPU_VIRTUAL_ADDRESS bva = ID3D12Resource_GetGPUVirtualAddress(blas.buf);
	const float ox[4] = { -0.82f, 0.14f, -0.82f, 0.14f };
	const float oy[4] = {  0.14f, 0.14f, -0.82f, -0.82f };
	for (UINT i = 0; i < 4; i++) {
		rt_set_identity_3x4(insts[i].Transform);
		insts[i].Transform[0][0] = 0.68f; insts[i].Transform[1][1] = 0.68f;
		insts[i].Transform[0][3] = ox[i]; insts[i].Transform[1][3] = oy[i]; insts[i].Transform[2][3] = 0.5f;
		insts[i].InstanceID = i; insts[i].InstanceMask = 0xFF; insts[i].AccelerationStructure = bva;
	}
	const WCHAR *s1_n[3] = { L"IndStage1RG_Top", L"IndStage1RG_Bot", L"IndStage1RG_Poison" };
	const WCHAR *s2_n[5] = { L"IndStage2RG_Q0", L"IndStage2RG_Q1", L"IndStage2RG_Q2", L"IndStage2RG_Q3", L"IndStage2RG_Poison" };
	const WCHAR *ms_n[1] = { L"IndMiss" }, *hg_n[1] = { L"HitInd" };
	UINT zero4[4] = { 0, 0, 0, 0 };

	if (rt_build_tlas_n(c, insts, 4, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &inst_buf, &tlas) ||
	    rt_fill_sbt(c, props, s1_n, NULL, 0, 3, &rg_s1) ||
	    rt_fill_sbt(c, props, s2_n, NULL, 0, 5, &rg_s2) ||
	    rt_fill_sbt(c, props, ms_n, NULL, 0, 1, &ms) ||
	    rt_fill_sbt(c, props, hg_n, NULL, 0, 1, &hg) ||
	    rt_bench_upload_default(c, zero4, sizeof(zero4), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &dummy_in) ||
	    rt_buf(c, &rt_default_heap, (UINT64)arg_stride * 4u, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &arg1) ||
	    rt_buf(c, &rt_default_heap, 256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &cnt1) ||
	    rt_buf(c, &rt_default_heap, (UINT64)arg_stride * 8u, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &arg2) ||
	    rt_buf(c, &rt_default_heap, 256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &cnt2) ||
	    rt_buf(c, &rt_default_heap, (UINT64)w * h * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &mid_buf) ||
	    rt_buf(c, &rt_default_heap, (UINT64)w * h * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &out_buf) ||
	    rt_alloc_list(c, &alloc, &cl))
		goto out;

	D3D12_GPU_VIRTUAL_ADDRESS va_rg1 = ID3D12Resource_GetGPUVirtualAddress(rg_s1);
	D3D12_GPU_VIRTUAL_ADDRESS va_rg2 = ID3D12Resource_GetGPUVirtualAddress(rg_s2);
	D3D12_GPU_VIRTUAL_ADDRESS va_ms  = ID3D12Resource_GetGPUVirtualAddress(ms);
	D3D12_GPU_VIRTUAL_ADDRESS va_hg  = ID3D12Resource_GetGPUVirtualAddress(hg);

	struct ind_gen_cb g1;
	memset(&g1, 0, sizeof(g1));
	g1.rg_lo = (UINT)(va_rg1 & 0xFFFFFFFFu); g1.rg_hi = (UINT)(va_rg1 >> 32);
	g1.ms_lo = (UINT)(va_ms  & 0xFFFFFFFFu); g1.ms_hi = (UINT)(va_ms  >> 32);
	g1.hg_lo = (UINT)(va_hg  & 0xFFFFFFFFu); g1.hg_hi = (UINT)(va_hg  >> 32);
	g1.dims[0] = w; g1.dims[1] = h; g1.dims[2] = RT_SBT_STRIDE; g1.dims[3] = arg_stride;
	g1.sizes[0] = RT_SBT_STRIDE; g1.sizes[1] = RT_SBT_STRIDE;
	struct ind_gen_cb g2 = g1;
	g2.rg_lo = (UINT)(va_rg2 & 0xFFFFFFFFu); g2.rg_hi = (UINT)(va_rg2 >> 32);
	if (rt_upload(c, &g1, sizeof(g1), &cb_gen1) || rt_upload(c, &g2, sizeof(g2), &cb_gen2))
		goto out;

	/* ONE command list: gen1 -> ExecuteIndirect(count=2/3) -> gen2(reads stage1) -> ExecuteIndirect(count=4/6) */
	ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_gen1);
	ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, gen_rs);
	ID3D12GraphicsCommandList4_SetComputeRootConstantBufferView(cl, 0, ID3D12Resource_GetGPUVirtualAddress(cb_gen1));
	ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(dummy_in));
	ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 2, ID3D12Resource_GetGPUVirtualAddress(arg1));
	ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 3, ID3D12Resource_GetGPUVirtualAddress(cnt1));
	ID3D12GraphicsCommandList4_Dispatch(cl, 1, 1, 1);
	rt_transition(cl, arg1, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
	rt_transition(cl, cnt1, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);

	UINT consts[4] = { w, h, 0xFFu, 0u };
	ID3D12GraphicsCommandList4_SetPipelineState1(cl, so);
	ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rt_rs);
	ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 0, ID3D12Resource_GetGPUVirtualAddress(tlas.buf));
	ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(mid_buf));
	ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 2, 4, consts, 0);
	ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 3, ID3D12Resource_GetGPUVirtualAddress(dummy_in));
	ID3D12GraphicsCommandList4_ExecuteIndirect(cl, csig, 3, arg1, 0, cnt1, 0);
	rt_uav_barrier(cl, mid_buf);
	rt_transition(cl, mid_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

	ID3D12GraphicsCommandList4_SetPipelineState(cl, pso_gen2);
	ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, gen_rs);
	ID3D12GraphicsCommandList4_SetComputeRootConstantBufferView(cl, 0, ID3D12Resource_GetGPUVirtualAddress(cb_gen2));
	ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(mid_buf));
	ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 2, ID3D12Resource_GetGPUVirtualAddress(arg2));
	ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 3, ID3D12Resource_GetGPUVirtualAddress(cnt2));
	ID3D12GraphicsCommandList4_Dispatch(cl, 1, 1, 1);
	rt_transition(cl, arg2, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
	rt_transition(cl, cnt2, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);

	ID3D12GraphicsCommandList4_SetPipelineState1(cl, so);
	ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rt_rs);
	ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 0, ID3D12Resource_GetGPUVirtualAddress(tlas.buf));
	ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(out_buf));
	ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 2, 4, consts, 0);
	ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 3, ID3D12Resource_GetGPUVirtualAddress(mid_buf));
	ID3D12GraphicsCommandList4_ExecuteIndirect(cl, csig, 6, arg2, 0, cnt2, 0);
	rt_uav_barrier(cl, out_buf);

	UINT gpu_c1 = 0, gpu_c2 = 0;
	if (rt_run_list(c, cl, "rt_indirect_nested") ||
	    rt_readback(c, cnt1, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, 4, &gpu_c1) ||
	    rt_readback(c, cnt2, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, 4, &gpu_c2) ||
	    rt_readback(c, out_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, (UINT64)w * h * 4, px))
		goto out;

	UINT poison_px = 0, q_lit[4] = { 0, 0, 0, 0 };
	for (UINT y = 0; y < h; y++) {
		for (UINT x = 0; x < w; x++) {
			UINT p = px[y * w + x];
			UINT r = p & 255u, g = (p >> 8) & 255u, b = (p >> 16) & 255u;
			if ((r == 255 && g == 0 && b == 255) || (r == 255 && g == 0 && b == 0))
				poison_px++;
			UINT q = (x >= 32 ? 1u : 0u) + (y >= 32 ? 2u : 0u);
			if (r > 70 || g > 70 || b > 70) q_lit[q]++;
		}
	}
	bool ok = (gpu_c1 == 2 && gpu_c2 == 4 && poison_px == 0 &&
		   q_lit[0] > 300 && q_lit[1] > 300 && q_lit[2] > 300 && q_lit[3] > 300);
	char sum[192];
	snprintf(sum, sizeof(sum), "gpu_counts=%u,%u poison=%u q_lit=%u,%u,%u,%u result=%s",
		 gpu_c1, gpu_c2, poison_px, q_lit[0], q_lit[1], q_lit[2], q_lit[3], ok ? "PASS" : "FAIL");
	rt_eng_save_out(c, "rt_indirect_nested", w, h, px, sum);
	printf("  rt_indirect_nested: %s\n", sum);
	rc = ok ? 0 : 1;
out:
	RT_RELEASE(cl); RT_RELEASE(alloc);
	RT_RELEASE(out_buf); RT_RELEASE(mid_buf);
	RT_RELEASE(cnt2); RT_RELEASE(arg2); RT_RELEASE(cnt1); RT_RELEASE(arg1);
	RT_RELEASE(cb_gen2); RT_RELEASE(cb_gen1);
	RT_RELEASE(hg); RT_RELEASE(ms); RT_RELEASE(rg_s2); RT_RELEASE(rg_s1);
	RT_RELEASE(dummy_in); RT_RELEASE(inst_buf); RT_RELEASE(vb);
	rt_free_as(&tlas); rt_free_as(&blas);
	RT_RELEASE(csig); RT_RELEASE(pso_gen2); RT_RELEASE(pso_gen1);
	RT_RELEASE(props); RT_RELEASE(so); RT_RELEASE(gen_rs); RT_RELEASE(rt_rs);
	free(px);
	return rc;
}
