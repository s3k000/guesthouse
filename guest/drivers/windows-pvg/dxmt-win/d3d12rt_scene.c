// SPDX-License-Identifier: MIT
//
// DXR 1.0 / 1.1 raytracing pipeline helpers and scene cases (part 2):
//   - rt_rec1/2/4 / rt_recursion: recursion depth 1, 2, 4 in a mirror hallway
//   - rt_instances: transforms, InstanceMask, InstanceID, HitGroupIndex offsets
//   - rt_indirect:  ExecuteIndirect(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS)

#include "d3d12rt.h"
#include "rt/rt_shaders.h"

static const float g_scene_tri[9] = {
	 0.0f,  0.65f, 0.0f,
	 0.65f, -0.55f, 0.0f,
	-0.65f, -0.55f, 0.0f,
};

static int run_rec_depth(struct rt_ctx *c, UINT depth, UINT *pixels_out)
{
	/* Parallel vertical mirrors at x = -0.80 and x = +0.80, z in [-1.5, 4.0], back wall at z = 4.0. */
	static const float left_mirror[18] = {
		-0.80f,  1.20f, -1.5f,  -0.80f,  1.20f, 4.0f,  -0.80f, -1.20f, 4.0f,
		-0.80f,  1.20f, -1.5f,  -0.80f, -1.20f, 4.0f,  -0.80f, -1.20f, -1.5f,
	};
	static const float right_mirror[18] = {
		 0.80f,  1.20f,  4.0f,   0.80f,  1.20f, -1.5f,  0.80f, -1.20f, -1.5f,
		 0.80f,  1.20f,  4.0f,   0.80f, -1.20f, -1.5f,  0.80f, -1.20f,  4.0f,
	};
	static const float back_wall[18] = {
		-0.80f,  1.20f,  4.0f,   0.80f,  1.20f,  4.0f,  0.80f, -1.20f,  4.0f,
		-0.80f,  1.20f,  4.0f,   0.80f, -1.20f,  4.0f, -0.80f, -1.20f,  4.0f,
	};
	struct rt_as_buf b0 = { 0 }, b1 = { 0 }, b2 = { 0 }, tlas = { 0 };
	ID3D12Resource *vb0 = NULL, *vb1 = NULL, *vb2 = NULL, *inst_buf = NULL;
	ID3D12RootSignature *rs = NULL;
	ID3D12StateObject *so = NULL;
	ID3D12StateObjectProperties *props = NULL;
	ID3D12Resource *rg = NULL, *ms = NULL, *hg = NULL;
	int rc = 1;

	if (!c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0))
		return 1;
	if (rt_build_blas_tri(c, left_mirror, 6, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb0, &b0) ||
	    rt_build_blas_tri(c, right_mirror, 6, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb1, &b1) ||
	    rt_build_blas_tri(c, back_wall, 6, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb2, &b2))
		goto out;

	D3D12_RAYTRACING_INSTANCE_DESC insts[3];
	memset(insts, 0, sizeof(insts));
	D3D12_GPU_VIRTUAL_ADDRESS vas[3] = {
		ID3D12Resource_GetGPUVirtualAddress(b0.buf),
		ID3D12Resource_GetGPUVirtualAddress(b1.buf),
		ID3D12Resource_GetGPUVirtualAddress(b2.buf),
	};
	for (UINT i = 0; i < 3; i++) {
		rt_set_identity_3x4(insts[i].Transform);
		insts[i].InstanceID = i;
		insts[i].InstanceMask = 0xFF;
		insts[i].AccelerationStructure = vas[i];
	}
	if (rt_build_tlas_n(c, insts, 3, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &inst_buf, &tlas) ||
	    rt_make_global_rs(c, &rs))
		goto out;

	D3D12_EXPORT_DESC exps[3] = {
		{ L"RayGenRec", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"MissRec", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"ClosestHitRec", NULL, D3D12_EXPORT_FLAG_NONE },
	};
	D3D12_DXIL_LIBRARY_DESC lib = { { rt_lib_recursion, sizeof(rt_lib_recursion) }, 3, exps };
	D3D12_HIT_GROUP_DESC hg_d = { L"HitRec", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"ClosestHitRec", NULL };
	D3D12_RAYTRACING_SHADER_CONFIG sc = { 16, 8 };
	D3D12_RAYTRACING_PIPELINE_CONFIG pc = { depth };
	D3D12_GLOBAL_ROOT_SIGNATURE grs = { rs };
	D3D12_STATE_SUBOBJECT subs[5] = {
		{ D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &lib },
		{ D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &hg_d },
		{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &sc },
		{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pc },
		{ D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &grs },
	};
	D3D12_STATE_OBJECT_DESC desc = { D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, 5, subs };
	if (FAILED(ID3D12Device5_CreateStateObject(c->dev5, &desc, &IID_ID3D12StateObject, (void **)&so)) ||
	    FAILED(ID3D12StateObject_QueryInterface(so, &IID_ID3D12StateObjectProperties, (void **)&props)))
		goto out;

	UINT64 rg_s = ID3D12StateObjectProperties_GetShaderStackSize(props, L"RayGenRec");
	UINT64 ch_s = ID3D12StateObjectProperties_GetShaderStackSize(props, L"HitRec::closesthit");
	UINT64 ms_s = ID3D12StateObjectProperties_GetShaderStackSize(props, L"MissRec");
	UINT64 max_leaf = ch_s > ms_s ? ch_s : ms_s;
	ID3D12StateObjectProperties_SetPipelineStackSize(props, rg_s + max_leaf * (UINT64)depth + 1024);

	const WCHAR *rg_n[1] = { L"RayGenRec" }, *ms_n[1] = { L"MissRec" }, *hg_n[1] = { L"HitRec" };
	if (rt_fill_sbt(c, props, rg_n, NULL, 0, 1, &rg) ||
	    rt_fill_sbt(c, props, ms_n, NULL, 0, 1, &ms) ||
	    rt_fill_sbt(c, props, hg_n, NULL, 0, 1, &hg) ||
	    rt_dispatch_rays(c, so, rs, ID3D12Resource_GetGPUVirtualAddress(tlas.buf), rg, ms, 1, hg, 1, NULL, 0,
			     c->width, c->height, depth, 0, "rt_recursion", pixels_out))
		goto out;
	rc = 0;
out:
	RT_RELEASE(hg); RT_RELEASE(ms); RT_RELEASE(rg);
	RT_RELEASE(props); RT_RELEASE(so); RT_RELEASE(rs);
	RT_RELEASE(inst_buf); RT_RELEASE(vb2); RT_RELEASE(vb1); RT_RELEASE(vb0);
	rt_free_as(&tlas); rt_free_as(&b2); rt_free_as(&b1); rt_free_as(&b0);
	return rc;
}

int case_rt_rec(struct rt_ctx *c, UINT depth)
{
	UINT w = c->width, h = c->height;
	UINT *px = (UINT *)calloc((size_t)w * h, sizeof(UINT));
	char stem[32], path[MAX_PATH];
	int rc;

	if (!px)
		return 1;
	rc = run_rec_depth(c, depth, px);
	if (rc == 0) {
		snprintf(stem, sizeof(stem), "rt_rec%u", depth);
		rt_out_path(c, stem, "ppm", path, sizeof(path));
		rt_write_ppm(path, w, h, px);
		printf("  %s: rendered %ux%u (depth=%u)\n", stem, w, h, depth);
	}
	free(px);
	return rc;
}

int case_rt_recursion(struct rt_ctx *c)
{
	UINT w = c->width, h = c->height, npix = w * h;
	UINT *p1 = (UINT *)calloc(npix, sizeof(UINT));
	UINT *p2 = (UINT *)calloc(npix, sizeof(UINT));
	UINT *p4 = (UINT *)calloc(npix, sizeof(UINT));
	char path[MAX_PATH];
	int rc = 1;

	if (!p1 || !p2 || !p4)
		goto out;
	if (run_rec_depth(c, 1, p1) || run_rec_depth(c, 2, p2) || run_rec_depth(c, 4, p4))
		goto out;

	rt_out_path(c, "rt_rec1", "ppm", path, sizeof(path)); rt_write_ppm(path, w, h, p1);
	rt_out_path(c, "rt_rec2", "ppm", path, sizeof(path)); rt_write_ppm(path, w, h, p2);
	rt_out_path(c, "rt_rec4", "ppm", path, sizeof(path)); rt_write_ppm(path, w, h, p4);

	UINT d12 = 0, d24 = 0;
	for (UINT i = 0; i < npix; i++) {
		if (p1[i] != p2[i]) d12++;
		if (p2[i] != p4[i]) d24++;
	}
	rt_out_path(c, "rt_recursion", "txt", path, sizeof(path));
	FILE *f = fopen(path, "w");
	if (f) {
		rt_print_env(&c->env, f);
		fprintf(f, "diff_1_2=%u\ndiff_2_4=%u\nresult=%s\n", d12, d24,
			(d12 > 50 && d24 > 10) ? "PASS" : "FAIL");
		fclose(f);
	}
	printf("  rt_recursion: diff(1,2)=%u diff(2,4)=%u\n", d12, d24);
	rc = (d12 > 50 && d24 > 10) ? 0 : 1;
out:
	free(p4); free(p2); free(p1);
	return rc;
}

int case_rt_instances(struct rt_ctx *c)
{
	UINT w = c->width, h = c->height, npix = w * h;
	UINT *px7 = (UINT *)calloc(npix, sizeof(UINT));
	UINT *px8 = (UINT *)calloc(npix, sizeof(UINT));
	struct rt_as_buf blas = { 0 }, tlas = { 0 };
	ID3D12Resource *vb = NULL, *inst_buf = NULL;
	ID3D12RootSignature *rs = NULL;
	ID3D12StateObject *so = NULL;
	ID3D12StateObjectProperties *props = NULL;
	ID3D12Resource *rg = NULL, *ms = NULL, *hg = NULL;
	char path[MAX_PATH];
	int rc = 1;

	if (!px7 || !px8 || !c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0))
		goto out;
	if (rt_build_blas_tri(c, g_scene_tri, 3, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb, &blas))
		goto out;

	D3D12_RAYTRACING_INSTANCE_DESC insts[4];
	D3D12_GPU_VIRTUAL_ADDRESS bva = ID3D12Resource_GetGPUVirtualAddress(blas.buf);
	memset(insts, 0, sizeof(insts));
	/* 0: top-left, mask 0x01, hit group 0 (red), ID 10 */
	rt_set_identity_3x4(insts[0].Transform);
	insts[0].Transform[0][0] = 0.45f; insts[0].Transform[1][1] = 0.45f;
	insts[0].Transform[0][3] = -0.45f; insts[0].Transform[1][3] = 0.45f;
	insts[0].InstanceID = 10; insts[0].InstanceMask = 0x01; insts[0].InstanceContributionToHitGroupIndex = 0;
	insts[0].AccelerationStructure = bva;

	/* 1: top-right, rotated 45 deg, mask 0x02, hit group 1 (green), ID 20 */
	rt_set_identity_3x4(insts[1].Transform);
	float cs = 0.45f * 0.70710678f;
	insts[1].Transform[0][0] = cs;  insts[1].Transform[0][1] = -cs; insts[1].Transform[0][3] = 0.45f;
	insts[1].Transform[1][0] = cs;  insts[1].Transform[1][1] = cs;  insts[1].Transform[1][3] = 0.45f;
	insts[1].InstanceID = 20; insts[1].InstanceMask = 0x02; insts[1].InstanceContributionToHitGroupIndex = 1;
	insts[1].AccelerationStructure = bva;

	/* 2: bottom-left, flipped Y, mask 0x04, hit group 2 (blue), ID 30 */
	rt_set_identity_3x4(insts[2].Transform);
	insts[2].Transform[0][0] = 0.45f; insts[2].Transform[1][1] = -0.45f;
	insts[2].Transform[0][3] = -0.45f; insts[2].Transform[1][3] = -0.45f;
	insts[2].InstanceID = 30; insts[2].InstanceMask = 0x04; insts[2].InstanceContributionToHitGroupIndex = 2;
	insts[2].AccelerationStructure = bva;

	/* 3: bottom-right, mask 0x08 (excluded by 0x07, included by 0x08), hit group 0, ID 40 */
	rt_set_identity_3x4(insts[3].Transform);
	insts[3].Transform[0][0] = 0.45f; insts[3].Transform[1][1] = 0.45f;
	insts[3].Transform[0][3] = 0.45f; insts[3].Transform[1][3] = -0.45f;
	insts[3].InstanceID = 40; insts[3].InstanceMask = 0x08; insts[3].InstanceContributionToHitGroupIndex = 0;
	insts[3].AccelerationStructure = bva;

	if (rt_build_tlas_n(c, insts, 4, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &inst_buf, &tlas) ||
	    rt_make_global_rs(c, &rs))
		goto out;

	D3D12_EXPORT_DESC exps[5] = {
		{ L"RayGenFeat", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"MissFeat", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"ClosestHitInst0", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"ClosestHitInst1", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"ClosestHitInst2", NULL, D3D12_EXPORT_FLAG_NONE },
	};
	D3D12_DXIL_LIBRARY_DESC lib = { { rt_lib_features, sizeof(rt_lib_features) }, 5, exps };
	D3D12_HIT_GROUP_DESC h0 = { L"HitInst0", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"ClosestHitInst0", NULL };
	D3D12_HIT_GROUP_DESC h1 = { L"HitInst1", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"ClosestHitInst1", NULL };
	D3D12_HIT_GROUP_DESC h2 = { L"HitInst2", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"ClosestHitInst2", NULL };
	D3D12_RAYTRACING_SHADER_CONFIG sc = { 16, 8 };
	D3D12_RAYTRACING_PIPELINE_CONFIG pc = { 1 };
	D3D12_GLOBAL_ROOT_SIGNATURE grs = { rs };
	D3D12_STATE_SUBOBJECT subs[7] = {
		{ D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &lib },
		{ D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &h0 },
		{ D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &h1 },
		{ D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &h2 },
		{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &sc },
		{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pc },
		{ D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &grs },
	};
	D3D12_STATE_OBJECT_DESC desc = { D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, 7, subs };
	if (FAILED(ID3D12Device5_CreateStateObject(c->dev5, &desc, &IID_ID3D12StateObject, (void **)&so)) ||
	    FAILED(ID3D12StateObject_QueryInterface(so, &IID_ID3D12StateObjectProperties, (void **)&props)))
		goto out;

	const WCHAR *rg_n[1] = { L"RayGenFeat" }, *ms_n[1] = { L"MissFeat" };
	const WCHAR *hg_n[3] = { L"HitInst0", L"HitInst1", L"HitInst2" };
	if (rt_fill_sbt(c, props, rg_n, NULL, 0, 1, &rg) ||
	    rt_fill_sbt(c, props, ms_n, NULL, 0, 1, &ms) ||
	    rt_fill_sbt(c, props, hg_n, NULL, 0, 3, &hg) ||
	    rt_dispatch_rays(c, so, rs, ID3D12Resource_GetGPUVirtualAddress(tlas.buf), rg, ms, 1, hg, 3, NULL, 0,
			     w, h, 0x07, 0, "rt_instances_m7", px7) ||
	    rt_dispatch_rays(c, so, rs, ID3D12Resource_GetGPUVirtualAddress(tlas.buf), rg, ms, 1, hg, 3, NULL, 0,
			     w, h, 0x08, 0, "rt_instances_m8", px8))
		goto out;

	UINT q0_red = 0, q1_grn = 0, q2_blu = 0, q3_m7 = 0, q3_m8_red = 0, other_m8 = 0;
	for (UINT y = 0; y < h; y++) {
		for (UINT x = 0; x < w; x++) {
			UINT p7 = px7[y * w + x], p8 = px8[y * w + x];
			UINT r7 = p7 & 255u, g7 = (p7 >> 8) & 255u, b7 = (p7 >> 16) & 255u;
			UINT r8 = p8 & 255u, g8 = (p8 >> 8) & 255u, b8 = (p8 >> 16) & 255u;
			if (x < w / 2 && y < h / 2 && r7 > 100) q0_red++;
			if (x >= w / 2 && y < h / 2 && g7 > 120) q1_grn++;
			if (x < w / 2 && y >= h / 2 && b7 > 120) q2_blu++;
			if (x >= w / 2 && y >= h / 2 && r7 > 80) q3_m7++;
			if (x >= w / 2 && y >= h / 2 && r8 > 180) q3_m8_red++;
			if (!(x >= w / 2 && y >= h / 2) && (r8 > 50 || g8 > 50 || b8 > 60)) other_m8++;
		}
	}
	rt_out_path(c, "rt_instances", "ppm", path, sizeof(path));
	rt_write_ppm(path, w, h, px7);
	rt_out_path(c, "rt_instances_m8", "ppm", path, sizeof(path));
	rt_write_ppm(path, w, h, px8);
	bool ok = q0_red > 20 && q1_grn > 20 && q2_blu > 20 && q3_m7 == 0 && q3_m8_red > 20 && other_m8 == 0;
	rt_out_path(c, "rt_instances", "txt", path, sizeof(path));
	FILE *f = fopen(path, "w");
	if (f) {
		rt_print_env(&c->env, f);
		fprintf(f, "q0_red=%u\nq1_grn=%u\nq2_blu=%u\nq3_m7=%u\nq3_m8_red=%u\nother_m8=%u\nresult=%s\n",
			q0_red, q1_grn, q2_blu, q3_m7, q3_m8_red, other_m8, ok ? "PASS" : "FAIL");
		fclose(f);
	}
	printf("  rt_instances: q0=%u q1=%u q2=%u q3(m7)=%u q3(m8)=%u other(m8)=%u\n",
	       q0_red, q1_grn, q2_blu, q3_m7, q3_m8_red, other_m8);
	rc = ok ? 0 : 1;
out:
	RT_RELEASE(hg); RT_RELEASE(ms); RT_RELEASE(rg);
	RT_RELEASE(props); RT_RELEASE(so); RT_RELEASE(rs);
	RT_RELEASE(inst_buf); RT_RELEASE(vb);
	rt_free_as(&tlas); rt_free_as(&blas);
	free(px8); free(px7);
	return rc;
}

int case_rt_indirect(struct rt_ctx *c)
{
	UINT w = c->width, h = c->height, npix = w * h;
	UINT *px_dir = (UINT *)calloc(npix, sizeof(UINT));
	UINT *px_ind = (UINT *)calloc(npix, sizeof(UINT));
	struct rt_as_buf blas = { 0 }, tlas = { 0 };
	ID3D12Resource *vb = NULL, *inst_buf = NULL, *out_buf = NULL, *arg_buf = NULL;
	ID3D12RootSignature *rs = NULL;
	ID3D12StateObject *so = NULL;
	ID3D12StateObjectProperties *props = NULL;
	ID3D12CommandSignature *csig = NULL;
	ID3D12Resource *rg = NULL, *ms = NULL, *hg = NULL;
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	char path[MAX_PATH];
	int rc = 1;

	if (!px_dir || !px_ind || !c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_1)) {
		printf("  FAIL: ExecuteIndirect DISPATCH_RAYS requires DXR 1.1\n");
		goto out;
	}
	if (rt_build_blas_tri(c, g_scene_tri, 3, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb, &blas) ||
	    rt_build_tlas_1(c, ID3D12Resource_GetGPUVirtualAddress(blas.buf), 0, 0xFF, 0,
			    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &inst_buf, &tlas) ||
	    rt_make_global_rs(c, &rs) || rt_build_basic_pso(c, rs, &so, &props))
		goto out;

	const WCHAR *rg_n[1] = { L"RayGenBasic" }, *ms_n[1] = { L"MissBasic" }, *hg_n[1] = { L"HitBasic" };
	if (rt_fill_sbt(c, props, rg_n, NULL, 0, 1, &rg) ||
	    rt_fill_sbt(c, props, ms_n, NULL, 0, 1, &ms) ||
	    rt_fill_sbt(c, props, hg_n, NULL, 0, 1, &hg))
		goto out;

	if (rt_dispatch_rays(c, so, rs, ID3D12Resource_GetGPUVirtualAddress(tlas.buf), rg, ms, 1, hg, 1, NULL, 0,
			     w, h, 0xFF, 0, "rt_indirect_ref", px_dir))
		goto out;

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
	if (rt_upload(c, &dr, sizeof(dr), &arg_buf))
		goto out;

	D3D12_INDIRECT_ARGUMENT_DESC iarg;
	memset(&iarg, 0, sizeof(iarg));
	iarg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS;
	D3D12_COMMAND_SIGNATURE_DESC csd;
	memset(&csd, 0, sizeof(csd));
	csd.ByteStride = sizeof(D3D12_DISPATCH_RAYS_DESC);
	csd.NumArgumentDescs = 1;
	csd.pArgumentDescs = &iarg;
	if (FAILED(ID3D12Device_CreateCommandSignature(c->dev, &csd, NULL, &IID_ID3D12CommandSignature, (void **)&csig))) {
		printf("  FAIL: CreateCommandSignature(DISPATCH_RAYS) failed\n");
		goto out;
	}
	if (rt_buf(c, &rt_default_heap, (UINT64)w * h * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &out_buf) ||
	    rt_alloc_list(c, &alloc, &cl))
		goto out;

	UINT consts[4] = { w, h, 0xFF, 0 };
	ID3D12GraphicsCommandList4_SetPipelineState1(cl, so);
	ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
	ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 0, ID3D12Resource_GetGPUVirtualAddress(tlas.buf));
	ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(out_buf));
	ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 2, 4, consts, 0);
	ID3D12GraphicsCommandList4_ExecuteIndirect(cl, csig, 1, arg_buf, 0, NULL, 0);
	rt_uav_barrier(cl, out_buf);
	if (rt_run_list(c, cl, "rt_indirect"))
		goto out;
	if (rt_readback(c, out_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, (UINT64)w * h * 4, px_ind))
		goto out;

	UINT diff = 0;
	for (UINT i = 0; i < npix; i++)
		if (px_dir[i] != px_ind[i]) diff++;
	rt_out_path(c, "rt_indirect", "ppm", path, sizeof(path));
	rt_write_ppm(path, w, h, px_ind);
	rt_out_path(c, "rt_indirect", "txt", path, sizeof(path));
	FILE *f = fopen(path, "w");
	if (f) {
		rt_print_env(&c->env, f);
		fprintf(f, "diff_vs_direct=%u\nresult=%s\n", diff, diff == 0 ? "PASS" : "FAIL");
		fclose(f);
	}
	printf("  rt_indirect: diff_vs_direct=%u/%u\n", diff, npix);
	rc = (diff == 0) ? 0 : 1;
out:
	RT_RELEASE(cl); RT_RELEASE(alloc);
	RT_RELEASE(out_buf); RT_RELEASE(csig); RT_RELEASE(arg_buf);
	RT_RELEASE(hg); RT_RELEASE(ms); RT_RELEASE(rg);
	RT_RELEASE(props); RT_RELEASE(so); RT_RELEASE(rs);
	RT_RELEASE(inst_buf); RT_RELEASE(vb);
	rt_free_as(&tlas); rt_free_as(&blas);
	free(px_ind); free(px_dir);
	return rc;
}
