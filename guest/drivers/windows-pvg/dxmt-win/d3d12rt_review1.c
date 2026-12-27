// SPDX-License-Identifier: MIT
//
// Review-driven DXR correctness cases (part 1):
//   1. rt_loops:       nested loops > 4096 steps in RG, CH, AH (+IgnoreHit) & multi-call CH
//   2. rt_sm66:        real DXC lib_6_6 (ResourceDescriptorHeap, uint64_t, wave ops, local RS)
//                      linked alongside lib_6_5 and lib_6_3 in one state object
//   3. rt_call_nested: 2-level nested CallShader inside callable shaders (RG & CH entry)
//   9. rt_null_as:     TraceRay + RayQuery against null TLAS (Location=0), excluded from 'all'

#include "d3d12rt.h"
#include "rt/rt_shaders.h"

/* Shared 4-slot review global root signature:
 *   0: t0 TLAS (root SRV)
 *   1: u0 RWStructuredBuffer<uint> (root UAV)
 *   2: b0 4 root 32-bit constants
 *   3: t1 StructuredBuffer<uint> (root SRV) */
int rt_make_review_rs(struct rt_ctx *c, ID3D12RootSignature **out)
{
	D3D12_ROOT_PARAMETER p[4];
	memset(p, 0, sizeof(p));
	p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; p[0].Descriptor.ShaderRegister = 0;
	p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; p[1].Descriptor.ShaderRegister = 0;
	p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	p[2].Constants.ShaderRegister = 0; p[2].Constants.Num32BitValues = 4;
	p[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; p[3].Descriptor.ShaderRegister = 1;
	return rt_make_rs(c, p, 4, D3D12_ROOT_SIGNATURE_FLAG_NONE, out);
}

/* =========================================================================
 * 1. rt_loops: nested 80x80 (=6400) loops in RG/CH/AH + 24x256 (=6144) CH
 * ========================================================================= */
int case_rt_loops(struct rt_ctx *c)
{
	const UINT w = 64, h = 64, loop_n = 80, multi_n = 24;
	ID3D12RootSignature *rs = NULL;
	ID3D12StateObject *so = NULL;
	ID3D12StateObjectProperties *props = NULL;
	ID3D12Resource *vb_op = NULL, *vb_no = NULL, *inst_buf = NULL;
	ID3D12Resource *rg = NULL, *ms = NULL, *hg = NULL;
	struct rt_as_buf blas_op = { 0 }, blas_no = { 0 }, tlas = { 0 };
	UINT *px = (UINT *)calloc((size_t)w * h, sizeof(UINT));
	int rc = 1;

	if (!px || !c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0)) {
		printf("  FAIL: DXR 1.0 required\n");
		goto out;
	}
	if (rt_build_blas_tri(c, rt_eng_quad, 6, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb_op, &blas_op) ||
	    rt_build_blas_tri(c, rt_eng_quad, 6, D3D12_RAYTRACING_GEOMETRY_FLAG_NONE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb_no, &blas_no))
		goto out;

	D3D12_RAYTRACING_INSTANCE_DESC insts[4];
	memset(insts, 0, sizeof(insts));
	D3D12_GPU_VIRTUAL_ADDRESS va_op = ID3D12Resource_GetGPUVirtualAddress(blas_op.buf);
	D3D12_GPU_VIRTUAL_ADDRESS va_no = ID3D12Resource_GetGPUVirtualAddress(blas_no.buf);

	/* 0: Q1 (CH 80x80), mask 0x01, HG 0 */
	rt_set_identity_3x4(insts[0].Transform); insts[0].Transform[2][3] = 0.5f;
	insts[0].InstanceID = 0; insts[0].InstanceMask = 0x01;
	insts[0].InstanceContributionToHitGroupIndex = 0; insts[0].AccelerationStructure = va_op;

	/* 1: Q2 front (AH 80x80 + IgnoreHit), mask 0x02, z=0.4, non-opaque, HG 1 */
	rt_set_identity_3x4(insts[1].Transform); insts[1].Transform[2][3] = 0.4f;
	insts[1].InstanceID = 1; insts[1].InstanceMask = 0x02;
	insts[1].InstanceContributionToHitGroupIndex = 1; insts[1].AccelerationStructure = va_no;

	/* 2: Q2 back (opaque blue), mask 0x02, z=0.8, HG 2 */
	rt_set_identity_3x4(insts[2].Transform); insts[2].Transform[2][3] = 0.8f;
	insts[2].InstanceID = 2; insts[2].InstanceMask = 0x02;
	insts[2].InstanceContributionToHitGroupIndex = 2; insts[2].AccelerationStructure = va_op;

	/* 3: Q3 (24 x 256 multi-call CH), mask 0x04, z=0.5, HG 3 */
	rt_set_identity_3x4(insts[3].Transform); insts[3].Transform[2][3] = 0.5f;
	insts[3].InstanceID = 3; insts[3].InstanceMask = 0x04;
	insts[3].InstanceContributionToHitGroupIndex = 3; insts[3].AccelerationStructure = va_op;

	if (rt_build_tlas_n(c, insts, 4, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE,
			    &inst_buf, &tlas) ||
	    rt_make_global_rs(c, &rs))
		goto out;

	static const WCHAR *const exp_n[7] = {
		L"LoopRG", L"LoopMiss", L"LoopCH_Nested", L"LoopAH_Nested",
		L"LoopCH_Front", L"LoopCH_Back", L"LoopCH_Multi",
	};
	D3D12_EXPORT_DESC exps[7];
	memset(exps, 0, sizeof(exps));
	for (int i = 0; i < 7; i++) exps[i].Name = exp_n[i];
	D3D12_DXIL_LIBRARY_DESC lib = { { rt_lib_loops, sizeof(rt_lib_loops) }, 7, exps };
	D3D12_HIT_GROUP_DESC h0 = { L"HitLoopCH",    D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL,             L"LoopCH_Nested", NULL };
	D3D12_HIT_GROUP_DESC h1 = { L"HitLoopAH",    D3D12_HIT_GROUP_TYPE_TRIANGLES, L"LoopAH_Nested", L"LoopCH_Front",  NULL };
	D3D12_HIT_GROUP_DESC h2 = { L"HitLoopBack",  D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL,             L"LoopCH_Back",   NULL };
	D3D12_HIT_GROUP_DESC h3 = { L"HitLoopMulti", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL,             L"LoopCH_Multi",  NULL };
	D3D12_RAYTRACING_SHADER_CONFIG sc = { 20, 8 };
	D3D12_RAYTRACING_PIPELINE_CONFIG pc = { 1 };
	D3D12_GLOBAL_ROOT_SIGNATURE gsub = { rs };
	D3D12_STATE_SUBOBJECT subs[8] = {
		{ D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &lib },
		{ D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &h0 },
		{ D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &h1 },
		{ D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &h2 },
		{ D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &h3 },
		{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &sc },
		{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pc },
		{ D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &gsub },
	};
	D3D12_STATE_OBJECT_DESC desc = { D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, 8, subs };
	HRESULT hr = ID3D12Device5_CreateStateObject(c->dev5, &desc, &IID_ID3D12StateObject, (void **)&so);
	if (FAILED(hr)) {
		printf("  FAIL: CreateStateObject(rt_loops) hr=0x%08lx\n", (unsigned long)hr);
		goto out;
	}
	if (FAILED(ID3D12StateObject_QueryInterface(so, &IID_ID3D12StateObjectProperties, (void **)&props)))
		goto out;

	const WCHAR *rg_n[1] = { L"LoopRG" }, *ms_n[1] = { L"LoopMiss" };
	const WCHAR *hg_n[4] = { L"HitLoopCH", L"HitLoopAH", L"HitLoopBack", L"HitLoopMulti" };
	if (rt_fill_sbt(c, props, rg_n, NULL, 0, 1, &rg) ||
	    rt_fill_sbt(c, props, ms_n, NULL, 0, 1, &ms) ||
	    rt_fill_sbt(c, props, hg_n, NULL, 0, 4, &hg))
		goto out;

	/* Pass loop_n=80 in mask slot (b0.z) and multi_n=24 in mode slot (b0.w) */
	if (rt_dispatch_rays(c, so, rs, ID3D12Resource_GetGPUVirtualAddress(tlas.buf),
			     rg, ms, 1, hg, 4, NULL, 0, w, h, loop_n, multi_n, "rt_loops", px))
		goto out;

	UINT q0_ok = 0, q1_ok = 0, q2_grn = 0, q2_blu = 0, q3_ok = 0;
	for (UINT y = 0; y < h; y++) {
		for (UINT x = 0; x < w; x++) {
			UINT p = px[y * w + x];
			UINT r = p & 255u, g = (p >> 8) & 255u, b = (p >> 16) & 255u;
			if (x < 32 && y < 32) {
				if (r >= 180) q0_ok++;
			} else if (x >= 32 && y < 32) {
				if (g >= 180) q1_ok++;
			} else if (x < 32 && y >= 32) {
				if (g >= 180 && b < 160) q2_grn++;
				if (b >= 200 && g < 200) q2_blu++;
			} else {
				if (r >= 220 && g >= 180) q3_ok++;
			}
		}
	}
	bool ok = (q0_ok == 1024 && q1_ok == 1024 && q2_grn >= 350 && q2_blu >= 350 &&
		   (q2_grn + q2_blu) == 1024 && q3_ok == 1024);
	char sum[192];
	snprintf(sum, sizeof(sum),
		 "loopN=%ux%u(=%u) multi=%ux256(=%u) q0_rg=%u/1024 q1_ch=%u/1024 q2_ah_grn=%u q2_ah_blu=%u q3_multi=%u/1024 result=%s",
		 loop_n, loop_n, loop_n * loop_n, multi_n, multi_n * 256u,
		 q0_ok, q1_ok, q2_grn, q2_blu, q3_ok, ok ? "PASS" : "FAIL");
	rt_eng_save_out(c, "rt_loops", w, h, px, sum);
	printf("  rt_loops: %s\n", sum);
	rc = ok ? 0 : 1;
out:
	RT_RELEASE(hg); RT_RELEASE(ms); RT_RELEASE(rg);
	RT_RELEASE(props); RT_RELEASE(so); RT_RELEASE(rs);
	RT_RELEASE(inst_buf); RT_RELEASE(vb_no); RT_RELEASE(vb_op);
	rt_free_as(&tlas); rt_free_as(&blas_no); rt_free_as(&blas_op);
	free(px);
	return rc;
}

/* =========================================================================
 * 2. rt_sm66: real DXC lib_6_6 + lib_6_5 + lib_6_3 in one state object
 * ========================================================================= */
int case_rt_sm66(struct rt_ctx *c)
{
	const UINT w = 64, h = 64, tex_idx = 3, buf_idx = 7, uav_idx = 11;
	ID3D12RootSignature *grs = NULL, *lrs = NULL;
	ID3D12StateObject *so = NULL;
	ID3D12StateObjectProperties *props = NULL;
	ID3D12DescriptorHeap *heap = NULL;
	ID3D12Resource *vb = NULL, *inst_buf = NULL, *tex = NULL, *tex_up = NULL;
	ID3D12Resource *key_buf = NULL, *out_buf = NULL, *dummy_uav = NULL;
	ID3D12Resource *rg = NULL, *ms = NULL, *hg = NULL;
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	struct rt_as_buf blas = { 0 }, tlas = { 0 };
	UINT *px = (UINT *)calloc((size_t)w * h, sizeof(UINT));
	int rc = 1;

	if (!px || !c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_1)) {
		printf("  FAIL: DXR 1.1 required for rt_sm66 (lib_6_6 + lib_6_5 + lib_6_3)\n");
		goto out;
	}
	printf("  rt_sm66: device max_sm=%x.%x (testing lib_6_6 + lib_6_5 + lib_6_3)\n",
	       c->env.max_sm >> 4, c->env.max_sm & 0xf);

	/* Global RS with CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED (SM 6.6 ResourceDescriptorHeap) */
	D3D12_ROOT_PARAMETER gp[3];
	memset(gp, 0, sizeof(gp));
	gp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; gp[0].Descriptor.ShaderRegister = 0;
	gp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; gp[1].Descriptor.ShaderRegister = 0;
	gp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	gp[2].Constants.ShaderRegister = 0; gp[2].Constants.Num32BitValues = 8;
	if (rt_make_rs(c, gp, 3, D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED, &grs))
		goto out;

	D3D12_ROOT_PARAMETER lp;
	memset(&lp, 0, sizeof(lp));
	lp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	lp.Constants.ShaderRegister = 1; lp.Constants.Num32BitValues = 4;
	if (rt_make_rs(c, &lp, 1, D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE, &lrs))
		goto out;

	/* Link lib_6_6 (RayGenSm66 + ClosestHitSm66) + lib_6_5 (MissSm65) + lib_6_3 (ClosestHitBasic) */
	D3D12_EXPORT_DESC e66[2] = {
		{ L"RayGenSm66", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"ClosestHitSm66", NULL, D3D12_EXPORT_FLAG_NONE },
	};
	D3D12_EXPORT_DESC e65[1] = { { L"MissSm65", NULL, D3D12_EXPORT_FLAG_NONE } };
	D3D12_EXPORT_DESC e63[1] = { { L"ClosestHitBasic", NULL, D3D12_EXPORT_FLAG_NONE } };

	D3D12_DXIL_LIBRARY_DESC l66 = { { rt_lib_sm66, sizeof(rt_lib_sm66) }, 2, e66 };
	D3D12_DXIL_LIBRARY_DESC l65 = { { rt_lib_sm65, sizeof(rt_lib_sm65) }, 1, e65 };
	D3D12_DXIL_LIBRARY_DESC l63 = { { rt_lib_basic, sizeof(rt_lib_basic) }, 1, e63 };
	D3D12_HIT_GROUP_DESC h66 = { L"HitSm66", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"ClosestHitSm66", NULL };
	D3D12_HIT_GROUP_DESC h63 = { L"HitSm63", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"ClosestHitBasic", NULL };
	D3D12_RAYTRACING_SHADER_CONFIG sc = { 16, 8 };
	D3D12_RAYTRACING_PIPELINE_CONFIG pc = { 1 };
	D3D12_GLOBAL_ROOT_SIGNATURE gsub = { grs };
	D3D12_LOCAL_ROOT_SIGNATURE lsub = { lrs };
	const WCHAR *assoc_exps[1] = { L"HitSm66" };

	D3D12_STATE_SUBOBJECT subs[10];
	memset(subs, 0, sizeof(subs));
	subs[0].Type = D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY; subs[0].pDesc = &l66;
	subs[1].Type = D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY; subs[1].pDesc = &l65;
	subs[2].Type = D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY; subs[2].pDesc = &l63;
	subs[3].Type = D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP; subs[3].pDesc = &h66;
	subs[4].Type = D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP; subs[4].pDesc = &h63;
	subs[5].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG; subs[5].pDesc = &sc;
	subs[6].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG; subs[6].pDesc = &pc;
	subs[7].Type = D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE; subs[7].pDesc = &gsub;
	subs[8].Type = D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE; subs[8].pDesc = &lsub;
	D3D12_SUBOBJECT_TO_EXPORTS_ASSOCIATION assoc = { &subs[8], 1, assoc_exps };
	subs[9].Type = D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION; subs[9].pDesc = &assoc;

	D3D12_STATE_OBJECT_DESC desc = { D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, 10, subs };
	HRESULT hr = ID3D12Device5_CreateStateObject(c->dev5, &desc, &IID_ID3D12StateObject, (void **)&so);
	if (FAILED(hr)) {
		printf("  FAIL: CreateStateObject(lib_6_6+lib_6_5+lib_6_3) hr=0x%08lx\n", (unsigned long)hr);
		char txt[MAX_PATH];
		rt_out_path(c, "rt_sm66", "txt", txt, sizeof(txt));
		FILE *f = fopen(txt, "w");
		if (f) {
			rt_print_env(&c->env, f);
			fprintf(f, "CreateStateObject_hr=0x%08lx\nresult=FAIL\n", (unsigned long)hr);
			fclose(f);
		}
		goto out;
	}
	if (FAILED(ID3D12StateObject_QueryInterface(so, &IID_ID3D12StateObjectProperties, (void **)&props)))
		goto out;

	/* Upload 16x16 RGBA8 texture + 16 uint64_t keys + output UAV in shader-visible heap */
	D3D12_RESOURCE_DESC td;
	memset(&td, 0, sizeof(td));
	td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	td.Width = 16; td.Height = 16; td.DepthOrArraySize = 1; td.MipLevels = 1;
	td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
	if (FAILED(ID3D12Device_CreateCommittedResource(c->dev, &rt_default_heap, D3D12_HEAP_FLAG_NONE,
							&td, D3D12_RESOURCE_STATE_COPY_DEST, NULL,
							&IID_ID3D12Resource, (void **)&tex)))
		goto out;

	unsigned char tex_data[16 * 256];
	memset(tex_data, 0, sizeof(tex_data));
	for (UINT y = 0; y < 16; y++) {
		for (UINT x = 0; x < 16; x++) {
			unsigned char *dst = &tex_data[y * 256 + x * 4];
			bool chk = ((x >> 2) ^ (y >> 2)) & 1;
			dst[0] = (unsigned char)(chk ? 220 : 80 + x * 10);
			dst[1] = (unsigned char)(chk ? 190 : 70 + y * 10);
			dst[2] = (unsigned char)(chk ? 90 : 210);
			dst[3] = 255;
		}
	}
	uint64_t keys[16];
	for (UINT i = 0; i < 16; i++)
		keys[i] = 0x9E3779B97F4A7C15ULL * (uint64_t)(i + 1u) ^ 0xBF58476D1CE4E5B9ULL;

	if (rt_upload(c, tex_data, sizeof(tex_data), &tex_up) ||
	    rt_bench_upload_default(c, keys, sizeof(keys), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &key_buf) ||
	    rt_buf(c, &rt_default_heap, (UINT64)w * h * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &out_buf) ||
	    rt_buf(c, &rt_default_heap, 256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &dummy_uav) ||
	    rt_alloc_list(c, &alloc, &cl))
		goto out;

	D3D12_TEXTURE_COPY_LOCATION tdst = { tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, { .SubresourceIndex = 0 } };
	D3D12_TEXTURE_COPY_LOCATION tsrc = { 0 };
	tsrc.pResource = tex_up;
	tsrc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	tsrc.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	tsrc.PlacedFootprint.Footprint.Width = 16;
	tsrc.PlacedFootprint.Footprint.Height = 16;
	tsrc.PlacedFootprint.Footprint.Depth = 1;
	tsrc.PlacedFootprint.Footprint.RowPitch = 256;
	ID3D12GraphicsCommandList4_CopyTextureRegion(cl, &tdst, 0, 0, 0, &tsrc, NULL);
	rt_transition(cl, tex, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	if (rt_run_list(c, cl, "rt_sm66_tex"))
		goto out;

	D3D12_DESCRIPTOR_HEAP_DESC hd = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16,
					  D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	if (FAILED(ID3D12Device_CreateDescriptorHeap(c->dev, &hd, &IID_ID3D12DescriptorHeap, (void **)&heap)))
		goto out;
	UINT inc = ID3D12Device_GetDescriptorHandleIncrementSize(c->dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	D3D12_CPU_DESCRIPTOR_HANDLE h0 = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(heap);

	D3D12_SHADER_RESOURCE_VIEW_DESC tsv;
	memset(&tsv, 0, sizeof(tsv));
	tsv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	tsv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
	tsv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	tsv.Texture2D.MipLevels = 1;
	ID3D12Device_CreateShaderResourceView(c->dev, tex, &tsv,
					      (D3D12_CPU_DESCRIPTOR_HANDLE){ h0.ptr + (SIZE_T)tex_idx * inc });

	D3D12_SHADER_RESOURCE_VIEW_DESC bsv;
	memset(&bsv, 0, sizeof(bsv));
	bsv.Format = DXGI_FORMAT_UNKNOWN;
	bsv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
	bsv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	bsv.Buffer.NumElements = 16;
	bsv.Buffer.StructureByteStride = sizeof(uint64_t);
	ID3D12Device_CreateShaderResourceView(c->dev, key_buf, &bsv,
					      (D3D12_CPU_DESCRIPTOR_HANDLE){ h0.ptr + (SIZE_T)buf_idx * inc });

	D3D12_UNORDERED_ACCESS_VIEW_DESC uv;
	memset(&uv, 0, sizeof(uv));
	uv.Format = DXGI_FORMAT_UNKNOWN;
	uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
	uv.Buffer.NumElements = w * h;
	uv.Buffer.StructureByteStride = 4;
	ID3D12Device_CreateUnorderedAccessView(c->dev, out_buf, NULL, &uv,
					       (D3D12_CPU_DESCRIPTOR_HANDLE){ h0.ptr + (SIZE_T)uav_idx * inc });

	if (rt_build_blas_tri(c, rt_eng_quad, 6, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb, &blas))
		goto out;
	D3D12_RAYTRACING_INSTANCE_DESC insts[2];
	memset(insts, 0, sizeof(insts));
	D3D12_GPU_VIRTUAL_ADDRESS bva = ID3D12Resource_GetGPUVirtualAddress(blas.buf);
	/* Left quad -> HitSm66 (lib_6_6) */
	rt_set_identity_3x4(insts[0].Transform);
	insts[0].Transform[0][0] = 0.85f; insts[0].Transform[1][1] = 1.70f;
	insts[0].Transform[0][3] = -0.90f; insts[0].Transform[1][3] = -0.85f; insts[0].Transform[2][3] = 0.5f;
	insts[0].InstanceID = 0; insts[0].InstanceMask = 0xFF;
	insts[0].InstanceContributionToHitGroupIndex = 0; insts[0].AccelerationStructure = bva;
	/* Top-right quad -> HitSm63 (lib_6_3) */
	rt_set_identity_3x4(insts[1].Transform);
	insts[1].Transform[0][0] = 0.80f; insts[1].Transform[1][1] = 0.80f;
	insts[1].Transform[0][3] = 0.08f; insts[1].Transform[1][3] = 0.05f; insts[1].Transform[2][3] = 0.5f;
	insts[1].InstanceID = 1; insts[1].InstanceMask = 0xFF;
	insts[1].InstanceContributionToHitGroupIndex = 1; insts[1].AccelerationStructure = bva;
	if (rt_build_tlas_n(c, insts, 2, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE,
			    &inst_buf, &tlas))
		goto out;

	const WCHAR *rg_n[1] = { L"RayGenSm66" }, *ms_n[1] = { L"MissSm65" };
	const WCHAR *hg_n[2] = { L"HitSm66", L"HitSm63" };
	float lcol0[4] = { 0.95f, 0.72f, 0.88f, 1.0f }, lcol1[4] = { 0, 0, 0, 0 };
	const void *lptrs[2] = { lcol0, lcol1 };
	if (rt_fill_sbt(c, props, rg_n, NULL, 0, 1, &rg) ||
	    rt_fill_sbt(c, props, ms_n, NULL, 0, 1, &ms) ||
	    rt_fill_sbt(c, props, hg_n, lptrs, 16, 2, &hg))
		goto out;

	ID3D12CommandAllocator_Reset(alloc);
	ID3D12GraphicsCommandList4_Reset(cl, alloc, NULL);
	ID3D12DescriptorHeap *heaps[1] = { heap };
	ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 1, heaps);
	ID3D12GraphicsCommandList4_SetPipelineState1(cl, so);
	ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, grs);
	ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 0, ID3D12Resource_GetGPUVirtualAddress(tlas.buf));
	ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(dummy_uav));
	UINT consts[8] = { w, h, 0xFFu, 0u, tex_idx, buf_idx, uav_idx, 0u };
	ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 2, 8, consts, 0);

	D3D12_DISPATCH_RAYS_DESC dr;
	memset(&dr, 0, sizeof(dr));
	dr.RayGenerationShaderRecord.StartAddress = ID3D12Resource_GetGPUVirtualAddress(rg);
	dr.RayGenerationShaderRecord.SizeInBytes = RT_SBT_STRIDE;
	dr.MissShaderTable.StartAddress = ID3D12Resource_GetGPUVirtualAddress(ms);
	dr.MissShaderTable.SizeInBytes = RT_SBT_STRIDE;
	dr.MissShaderTable.StrideInBytes = RT_SBT_STRIDE;
	dr.HitGroupTable.StartAddress = ID3D12Resource_GetGPUVirtualAddress(hg);
	dr.HitGroupTable.SizeInBytes = 2 * RT_SBT_STRIDE;
	dr.HitGroupTable.StrideInBytes = RT_SBT_STRIDE;
	dr.Width = w; dr.Height = h; dr.Depth = 1;
	ID3D12GraphicsCommandList4_DispatchRays(cl, &dr);
	rt_uav_barrier(cl, out_buf);
	if (rt_run_list(c, cl, "rt_sm66") ||
	    rt_readback(c, out_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, (UINT64)w * h * 4, px))
		goto out;

	UINT bad_wave = 0, bad_rq = 0;
	for (UINT i = 0; i < w * h; i++) {
		UINT r = px[i] & 255u, g = (px[i] >> 8) & 255u, b = (px[i] >> 16) & 255u;
		if (r == 255 && g == 0 && b == 255) bad_wave++;
		if (r >= 250 && g == 0 && b <= 32) bad_rq++;
	}
	UINT uniq = rt_eng_count_uniq(px, w * h);
	bool ok = (bad_wave == 0 && bad_rq == 0 && uniq >= 64);
	char sum[160];
	snprintf(sum, sizeof(sum), "sm=%x.%x bad_wave=%u bad_rq=%u unique_colors=%u result=%s",
		 c->env.max_sm >> 4, c->env.max_sm & 0xf, bad_wave, bad_rq, uniq, ok ? "PASS" : "FAIL");
	rt_eng_save_out(c, "rt_sm66", w, h, px, sum);
	printf("  rt_sm66: %s\n", sum);
	rc = ok ? 0 : 1;
out:
	RT_RELEASE(cl); RT_RELEASE(alloc);
	RT_RELEASE(hg); RT_RELEASE(ms); RT_RELEASE(rg);
	RT_RELEASE(dummy_uav); RT_RELEASE(out_buf); RT_RELEASE(key_buf);
	RT_RELEASE(tex_up); RT_RELEASE(tex); RT_RELEASE(heap);
	RT_RELEASE(props); RT_RELEASE(so); RT_RELEASE(lrs); RT_RELEASE(grs);
	RT_RELEASE(inst_buf); RT_RELEASE(vb);
	rt_free_as(&tlas); rt_free_as(&blas);
	free(px);
	return rc;
}

/* =========================================================================
 * 3. rt_call_nested: 2-level nested CallShader inside callable shaders
 * ========================================================================= */
int case_rt_call_nested(struct rt_ctx *c)
{
	const UINT w = 64, h = 64;
	ID3D12RootSignature *rs = NULL;
	ID3D12StateObject *so = NULL;
	ID3D12StateObjectProperties *props = NULL;
	ID3D12Resource *vb = NULL, *inst_buf = NULL, *dummy_in = NULL, *out_buf = NULL;
	ID3D12Resource *rg = NULL, *ms = NULL, *hg = NULL, *cb = NULL;
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	struct rt_as_buf blas = { 0 }, tlas = { 0 };
	UINT *px = (UINT *)calloc((size_t)w * h, sizeof(UINT));
	int rc = 1;

	if (!px || !c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0)) {
		printf("  FAIL: DXR 1.0 required\n");
		goto out;
	}
	if (rt_make_review_rs(c, &rs))
		goto out;

	static const WCHAR *const exp_n[7] = {
		L"CallNestRG", L"CallNestMiss", L"CallNestCH",
		L"CallL1_A", L"CallL1_B", L"CallL2_A", L"CallL2_B",
	};
	D3D12_EXPORT_DESC exps[7];
	memset(exps, 0, sizeof(exps));
	for (int i = 0; i < 7; i++) exps[i].Name = exp_n[i];
	D3D12_DXIL_LIBRARY_DESC lib = { { rt_lib_review, sizeof(rt_lib_review) }, 7, exps };
	D3D12_HIT_GROUP_DESC h0 = { L"HitCallNest", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"CallNestCH", NULL };
	D3D12_RAYTRACING_SHADER_CONFIG sc = { 24, 8 };
	D3D12_RAYTRACING_PIPELINE_CONFIG pc = { 2 };
	D3D12_GLOBAL_ROOT_SIGNATURE gsub = { rs };
	D3D12_STATE_SUBOBJECT subs[5] = {
		{ D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &lib },
		{ D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &h0 },
		{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &sc },
		{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pc },
		{ D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &gsub },
	};
	D3D12_STATE_OBJECT_DESC desc = { D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, 5, subs };
	HRESULT hr = ID3D12Device5_CreateStateObject(c->dev5, &desc, &IID_ID3D12StateObject, (void **)&so);
	if (FAILED(hr)) {
		printf("  FAIL: CreateStateObject(rt_call_nested) hr=0x%08lx\n", (unsigned long)hr);
		char txt[MAX_PATH];
		rt_out_path(c, "rt_call_nested", "txt", txt, sizeof(txt));
		FILE *f = fopen(txt, "w");
		if (f) {
			rt_print_env(&c->env, f);
			fprintf(f, "CreateStateObject_hr=0x%08lx\nresult=FAIL\n", (unsigned long)hr);
			fclose(f);
		}
		goto out;
	}
	if (FAILED(ID3D12StateObject_QueryInterface(so, &IID_ID3D12StateObjectProperties, (void **)&props)))
		goto out;

	if (rt_build_blas_tri(c, rt_eng_quad, 6, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb, &blas))
		goto out;
	D3D12_RAYTRACING_INSTANCE_DESC inst;
	memset(&inst, 0, sizeof(inst));
	rt_set_identity_3x4(inst.Transform);
	inst.Transform[0][0] = 1.85f; inst.Transform[1][1] = 1.85f;
	inst.Transform[0][3] = -0.925f; inst.Transform[1][3] = -0.925f; inst.Transform[2][3] = 0.5f;
	inst.InstanceMask = 0xFF;
	inst.AccelerationStructure = ID3D12Resource_GetGPUVirtualAddress(blas.buf);
	if (rt_build_tlas_n(c, &inst, 1, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &inst_buf, &tlas))
		goto out;

	const WCHAR *rg_n[1] = { L"CallNestRG" }, *ms_n[1] = { L"CallNestMiss" }, *hg_n[1] = { L"HitCallNest" };
	const WCHAR *cb_n[4] = { L"CallL1_A", L"CallL1_B", L"CallL2_A", L"CallL2_B" };
	UINT zero4[4] = { 0, 0, 0, 0 };
	if (rt_fill_sbt(c, props, rg_n, NULL, 0, 1, &rg) ||
	    rt_fill_sbt(c, props, ms_n, NULL, 0, 1, &ms) ||
	    rt_fill_sbt(c, props, hg_n, NULL, 0, 1, &hg) ||
	    rt_fill_sbt(c, props, cb_n, NULL, 0, 4, &cb) ||
	    rt_bench_upload_default(c, zero4, sizeof(zero4), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &dummy_in) ||
	    rt_buf(c, &rt_default_heap, (UINT64)w * h * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &out_buf) ||
	    rt_alloc_list(c, &alloc, &cl))
		goto out;

	UINT consts[4] = { w, h, 0xFFu, 0u };
	ID3D12GraphicsCommandList4_SetPipelineState1(cl, so);
	ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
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
	dr.HitGroupTable.SizeInBytes = RT_SBT_STRIDE; dr.HitGroupTable.StrideInBytes = RT_SBT_STRIDE;
	dr.CallableShaderTable.StartAddress = ID3D12Resource_GetGPUVirtualAddress(cb);
	dr.CallableShaderTable.SizeInBytes = 4 * RT_SBT_STRIDE; dr.CallableShaderTable.StrideInBytes = RT_SBT_STRIDE;
	dr.Width = w; dr.Height = h; dr.Depth = 1;
	ID3D12GraphicsCommandList4_DispatchRays(cl, &dr);
	rt_uav_barrier(cl, out_buf);
	if (rt_run_list(c, cl, "rt_call_nested") ||
	    rt_readback(c, out_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, (UINT64)w * h * 4, px))
		goto out;

	UINT bad_red = 0;
	for (UINT i = 0; i < w * h; i++) {
		UINT r = px[i] & 255u, g = (px[i] >> 8) & 255u, b = (px[i] >> 16) & 255u;
		if (r == 255 && g == 0 && b == 0) bad_red++;
	}
	UINT uniq = rt_eng_count_uniq(px, w * h);
	bool ok = (bad_red == 0 && uniq >= 16);
	char sum[128];
	snprintf(sum, sizeof(sum), "levels=2 bad_depth_px=%u unique_colors=%u result=%s",
		 bad_red, uniq, ok ? "PASS" : "FAIL");
	rt_eng_save_out(c, "rt_call_nested", w, h, px, sum);
	printf("  rt_call_nested: %s\n", sum);
	rc = ok ? 0 : 1;
out:
	RT_RELEASE(cl); RT_RELEASE(alloc);
	RT_RELEASE(out_buf); RT_RELEASE(dummy_in);
	RT_RELEASE(cb); RT_RELEASE(hg); RT_RELEASE(ms); RT_RELEASE(rg);
	RT_RELEASE(props); RT_RELEASE(so); RT_RELEASE(rs);
	RT_RELEASE(inst_buf); RT_RELEASE(vb);
	rt_free_as(&tlas); rt_free_as(&blas);
	free(px);
	return rc;
}

/* =========================================================================
 * 9. rt_null_as: TraceRay + RayQuery against null TLAS (Location=0)
 *    Excluded from 'all' and 'review' until drivers guard null-AS derefs.
 * ========================================================================= */
int case_rt_null_as(struct rt_ctx *c)
{
	const UINT w = 64, h = 64, hh = 32;
	ID3D12RootSignature *rs = NULL;
	ID3D12StateObject *so = NULL;
	ID3D12StateObjectProperties *props = NULL;
	ID3D12PipelineState *cs_pso = NULL;
	ID3D12DescriptorHeap *heap = NULL;
	ID3D12Resource *out_tr = NULL, *out_rq = NULL, *rg = NULL, *ms = NULL, *hg = NULL;
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	UINT *px = (UINT *)calloc((size_t)w * h, sizeof(UINT));
	int rc = 1;

	if (!px || !c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_1)) {
		printf("  FAIL: DXR 1.1 required for rt_null_as\n");
		goto out;
	}
	D3D12_DESCRIPTOR_RANGE rng = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
	D3D12_ROOT_PARAMETER rp[3];
	memset(rp, 0, sizeof(rp));
	rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	rp[0].DescriptorTable.NumDescriptorRanges = 1; rp[0].DescriptorTable.pDescriptorRanges = &rng;
	rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; rp[1].Descriptor.ShaderRegister = 0;
	rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	rp[2].Constants.ShaderRegister = 0; rp[2].Constants.Num32BitValues = 4;
	if (rt_make_rs(c, rp, 3, D3D12_ROOT_SIGNATURE_FLAG_NONE, &rs))
		goto out;

	D3D12_DESCRIPTOR_HEAP_DESC hd = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1,
					  D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	if (FAILED(ID3D12Device_CreateDescriptorHeap(c->dev, &hd, &IID_ID3D12DescriptorHeap, (void **)&heap)))
		goto out;
	D3D12_SHADER_RESOURCE_VIEW_DESC sv;
	memset(&sv, 0, sizeof(sv));
	sv.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
	sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	sv.RaytracingAccelerationStructure.Location = 0; /* NULL acceleration structure */
	ID3D12Device_CreateShaderResourceView(c->dev, NULL, &sv,
					      ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(heap));

	D3D12_EXPORT_DESC exps[3] = {
		{ L"NullAsRG", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"NullAsMiss", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"NullAsCH", NULL, D3D12_EXPORT_FLAG_NONE },
	};
	D3D12_DXIL_LIBRARY_DESC lib = { { rt_lib_null_as, sizeof(rt_lib_null_as) }, 3, exps };
	D3D12_HIT_GROUP_DESC h0 = { L"HitNullAs", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"NullAsCH", NULL };
	D3D12_RAYTRACING_SHADER_CONFIG sc = { 20, 8 };
	D3D12_RAYTRACING_PIPELINE_CONFIG pc = { 1 };
	D3D12_GLOBAL_ROOT_SIGNATURE gsub = { rs };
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

	D3D12_COMPUTE_PIPELINE_STATE_DESC cpd;
	memset(&cpd, 0, sizeof(cpd));
	cpd.pRootSignature = rs;
	cpd.CS.pShaderBytecode = rt_cs_rq_null;
	cpd.CS.BytecodeLength = sizeof(rt_cs_rq_null);
	if (FAILED(ID3D12Device_CreateComputePipelineState(c->dev, &cpd, &IID_ID3D12PipelineState, (void **)&cs_pso)))
		goto out;

	const WCHAR *rg_n[1] = { L"NullAsRG" }, *ms_n[1] = { L"NullAsMiss" }, *hg_n[1] = { L"HitNullAs" };
	if (rt_fill_sbt(c, props, rg_n, NULL, 0, 1, &rg) ||
	    rt_fill_sbt(c, props, ms_n, NULL, 0, 1, &ms) ||
	    rt_fill_sbt(c, props, hg_n, NULL, 0, 1, &hg) ||
	    rt_buf(c, &rt_default_heap, (UINT64)w * hh * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &out_tr) ||
	    rt_buf(c, &rt_default_heap, (UINT64)w * hh * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &out_rq) ||
	    rt_alloc_list(c, &alloc, &cl))
		goto out;

	ID3D12DescriptorHeap *heaps[1] = { heap };
	D3D12_GPU_DESCRIPTOR_HANDLE gpu0 = ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(heap);
	UINT consts[4] = { w, hh, 0, 0 };
	ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 1, heaps);
	ID3D12GraphicsCommandList4_SetPipelineState1(cl, so);
	ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
	ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 0, gpu0);
	ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(out_tr));
	ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 2, 4, consts, 0);
	D3D12_DISPATCH_RAYS_DESC dr;
	memset(&dr, 0, sizeof(dr));
	dr.RayGenerationShaderRecord.StartAddress = ID3D12Resource_GetGPUVirtualAddress(rg);
	dr.RayGenerationShaderRecord.SizeInBytes = RT_SBT_STRIDE;
	dr.MissShaderTable.StartAddress = ID3D12Resource_GetGPUVirtualAddress(ms);
	dr.MissShaderTable.SizeInBytes = RT_SBT_STRIDE; dr.MissShaderTable.StrideInBytes = RT_SBT_STRIDE;
	dr.HitGroupTable.StartAddress = ID3D12Resource_GetGPUVirtualAddress(hg);
	dr.HitGroupTable.SizeInBytes = RT_SBT_STRIDE; dr.HitGroupTable.StrideInBytes = RT_SBT_STRIDE;
	dr.Width = w; dr.Height = hh; dr.Depth = 1;
	ID3D12GraphicsCommandList4_DispatchRays(cl, &dr);
	rt_uav_barrier(cl, out_tr);
	if (rt_run_list(c, cl, "rt_null_as_trace"))
		goto out;

	ID3D12CommandAllocator_Reset(alloc);
	ID3D12GraphicsCommandList4_Reset(cl, alloc, NULL);
	ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 1, heaps);
	ID3D12GraphicsCommandList4_SetPipelineState(cl, cs_pso);
	ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
	ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 0, gpu0);
	ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(out_rq));
	ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 2, 4, consts, 0);
	ID3D12GraphicsCommandList4_Dispatch(cl, (w + 7u) / 8u, (hh + 7u) / 8u, 1);
	rt_uav_barrier(cl, out_rq);
	if (rt_run_list(c, cl, "rt_null_as_rq") ||
	    rt_readback(c, out_tr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, (UINT64)w * hh * 4, px) ||
	    rt_readback(c, out_rq, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, (UINT64)w * hh * 4, px + w * hh))
		goto out;

	UINT tr_ok = 0, rq_ok = 0;
	for (UINT i = 0; i < w * hh; i++) {
		UINT p = px[i], r = p & 255u, g = (p >> 8) & 255u;
		if (g >= 150 && r < 80) tr_ok++;
		UINT q = px[w * hh + i], qr = q & 255u, qb = (q >> 16) & 255u;
		if (qb >= 200 && qr < 80) rq_ok++;
	}
	bool ok = (tr_ok == w * hh && rq_ok == w * hh);
	char sum[128];
	snprintf(sum, sizeof(sum), "trace_miss=%u/%u rq_nothing=%u/%u result=%s",
		 tr_ok, w * hh, rq_ok, w * hh, ok ? "PASS" : "FAIL");
	rt_eng_save_out(c, "rt_null_as", w, h, px, sum);
	printf("  rt_null_as: %s\n", sum);
	rc = ok ? 0 : 1;
out:
	RT_RELEASE(cl); RT_RELEASE(alloc);
	RT_RELEASE(out_rq); RT_RELEASE(out_tr);
	RT_RELEASE(hg); RT_RELEASE(ms); RT_RELEASE(rg);
	RT_RELEASE(cs_pso); RT_RELEASE(props); RT_RELEASE(so);
	RT_RELEASE(heap); RT_RELEASE(rs);
	free(px);
	return rc;
}
