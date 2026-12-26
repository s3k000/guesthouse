// SPDX-License-Identifier: MIT
//
// DXR 1.0 raytracing pipeline helpers and feature cases (part 1):
//   - rt_basic:    RayGen / Miss / ClosestHit
//   - rt_anyhit:   non-opaque AnyHit alpha cutout revealing background triangle
//   - rt_aabb:     procedural AABB BLAS + Intersection shader (2 spheres)
//   - rt_callable: 2 Callable shaders selected by PrimitiveIndex
//   - rt_local_rs: local root signature 32-bit constants per hit group SBT record

#include "d3d12rt.h"
#include "rt/rt_shaders.h"

static const float g_tri_center[9] = {
	 0.0f,  0.65f, 0.0f,
	 0.65f, -0.55f, 0.0f,
	-0.65f, -0.55f, 0.0f,
};

int rt_make_global_rs(struct rt_ctx *c, ID3D12RootSignature **out)
{
	D3D12_ROOT_PARAMETER p[3];

	memset(p, 0, sizeof(p));
	p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
	p[0].Descriptor.ShaderRegister = 0;
	p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
	p[1].Descriptor.ShaderRegister = 0;
	p[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	p[2].Constants.ShaderRegister = 0;
	p[2].Constants.Num32BitValues = 4;
	return rt_make_rs(c, p, 3, D3D12_ROOT_SIGNATURE_FLAG_NONE, out);
}

static int make_local_rs_tint(struct rt_ctx *c, ID3D12RootSignature **out)
{
	D3D12_ROOT_PARAMETER p;

	memset(&p, 0, sizeof(p));
	p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	p.Constants.ShaderRegister = 0;
	p.Constants.RegisterSpace = 1;
	p.Constants.Num32BitValues = 4;
	return rt_make_rs(c, &p, 1, D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE, out);
}

int rt_fill_sbt(struct rt_ctx *c, ID3D12StateObjectProperties *props,
		const WCHAR *const *names, const void *const *local_data, UINT local_bytes,
		UINT count, ID3D12Resource **out_buf)
{
	UINT64 total = (UINT64)count * RT_SBT_STRIDE;
	unsigned char *mem = (unsigned char *)calloc(1, (size_t)total);
	int rc = 1;

	if (!mem)
		return 1;
	for (UINT i = 0; i < count; i++) {
		void *id = ID3D12StateObjectProperties_GetShaderIdentifier(props, names[i]);
		if (!id) {
			printf("  FAIL: GetShaderIdentifier(%ls) returned NULL\n", names[i]);
			goto out;
		}
		memcpy(mem + (size_t)i * RT_SBT_STRIDE, id, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
		if (local_data && local_data[i] && local_bytes)
			memcpy(mem + (size_t)i * RT_SBT_STRIDE + D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES,
			       local_data[i], local_bytes);
	}
	rc = rt_upload(c, mem, total, out_buf);
out:
	free(mem);
	return rc;
}

int rt_dispatch_rays(struct rt_ctx *c, ID3D12StateObject *so, ID3D12RootSignature *rs,
		     D3D12_GPU_VIRTUAL_ADDRESS tlas_va,
		     ID3D12Resource *rg_sbt, ID3D12Resource *ms_sbt, UINT ms_count,
		     ID3D12Resource *hg_sbt, UINT hg_count,
		     ID3D12Resource *call_sbt, UINT call_count,
		     UINT w, UINT h, UINT mask, UINT mode, const char *label, UINT *pixels_out)
{
	ID3D12Resource *out_buf = NULL;
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	D3D12_DISPATCH_RAYS_DESC dr;
	UINT consts[4] = { w, h, mask, mode };
	int rc = 1;

	if (rt_buf(c, &rt_default_heap, (UINT64)w * h * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &out_buf))
		goto out;
	if (rt_alloc_list(c, &alloc, &cl))
		goto out;

	ID3D12GraphicsCommandList4_SetPipelineState1(cl, so);
	ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
	ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 0, tlas_va);
	ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(out_buf));
	ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 2, 4, consts, 0);

	memset(&dr, 0, sizeof(dr));
	dr.RayGenerationShaderRecord.StartAddress = ID3D12Resource_GetGPUVirtualAddress(rg_sbt);
	dr.RayGenerationShaderRecord.SizeInBytes = RT_SBT_STRIDE;
	dr.MissShaderTable.StartAddress = ID3D12Resource_GetGPUVirtualAddress(ms_sbt);
	dr.MissShaderTable.SizeInBytes = (UINT64)ms_count * RT_SBT_STRIDE;
	dr.MissShaderTable.StrideInBytes = RT_SBT_STRIDE;
	dr.HitGroupTable.StartAddress = ID3D12Resource_GetGPUVirtualAddress(hg_sbt);
	dr.HitGroupTable.SizeInBytes = (UINT64)hg_count * RT_SBT_STRIDE;
	dr.HitGroupTable.StrideInBytes = RT_SBT_STRIDE;
	if (call_sbt && call_count) {
		dr.CallableShaderTable.StartAddress = ID3D12Resource_GetGPUVirtualAddress(call_sbt);
		dr.CallableShaderTable.SizeInBytes = (UINT64)call_count * RT_SBT_STRIDE;
		dr.CallableShaderTable.StrideInBytes = RT_SBT_STRIDE;
	}
	dr.Width = w;
	dr.Height = h;
	dr.Depth = 1;

	ID3D12GraphicsCommandList4_DispatchRays(cl, &dr);
	rt_uav_barrier(cl, out_buf);
	if (rt_run_list(c, cl, label))
		goto out;
	if (rt_readback(c, out_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, (UINT64)w * h * 4, pixels_out))
		goto out;
	rc = 0;
out:
	RT_RELEASE(cl);
	RT_RELEASE(alloc);
	RT_RELEASE(out_buf);
	return rc;
}

int rt_build_basic_pso(struct rt_ctx *c, ID3D12RootSignature *rs,
		       ID3D12StateObject **so_out, ID3D12StateObjectProperties **props_out)
{
	D3D12_EXPORT_DESC exps[3] = {
		{ L"RayGenBasic", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"MissBasic", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"ClosestHitBasic", NULL, D3D12_EXPORT_FLAG_NONE },
	};
	D3D12_DXIL_LIBRARY_DESC lib = { { rt_lib_basic, sizeof(rt_lib_basic) }, 3, exps };
	D3D12_HIT_GROUP_DESC hg = { L"HitBasic", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"ClosestHitBasic", NULL };
	D3D12_RAYTRACING_SHADER_CONFIG sc = { 16, 8 };
	D3D12_RAYTRACING_PIPELINE_CONFIG pc = { 1 };
	D3D12_GLOBAL_ROOT_SIGNATURE grs = { rs };
	D3D12_STATE_SUBOBJECT subs[5] = {
		{ D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &lib },
		{ D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &hg },
		{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &sc },
		{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pc },
		{ D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &grs },
	};
	D3D12_STATE_OBJECT_DESC desc = { D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, 5, subs };

	RT_CHECK("CreateStateObject(basic)",
		 ID3D12Device5_CreateStateObject(c->dev5, &desc, &IID_ID3D12StateObject, (void **)so_out));
	RT_CHECK("QI(StateObjectProperties)",
		 ID3D12StateObject_QueryInterface(*so_out, &IID_ID3D12StateObjectProperties, (void **)props_out));
	return 0;
}

int rt_run_basic_trace(struct rt_ctx *c, D3D12_GPU_VIRTUAL_ADDRESS tlas_va, UINT w, UINT h, UINT mask,
		       UINT *pixels_out)
{
	ID3D12RootSignature *rs = NULL;
	ID3D12StateObject *so = NULL;
	ID3D12StateObjectProperties *props = NULL;
	ID3D12Resource *rg = NULL, *ms = NULL, *hg = NULL;
	const WCHAR *rg_n[1] = { L"RayGenBasic" };
	const WCHAR *ms_n[1] = { L"MissBasic" };
	const WCHAR *hg_n[1] = { L"HitBasic" };
	int rc = 1;

	if (!c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0))
		return 1;
	if (rt_make_global_rs(c, &rs) || rt_build_basic_pso(c, rs, &so, &props))
		goto out;
	if (rt_fill_sbt(c, props, rg_n, NULL, 0, 1, &rg) ||
	    rt_fill_sbt(c, props, ms_n, NULL, 0, 1, &ms) ||
	    rt_fill_sbt(c, props, hg_n, NULL, 0, 1, &hg))
		goto out;
	rc = rt_dispatch_rays(c, so, rs, tlas_va, rg, ms, 1, hg, 1, NULL, 0, w, h, mask, 0, "rt_basic", pixels_out);
out:
	RT_RELEASE(hg);
	RT_RELEASE(ms);
	RT_RELEASE(rg);
	RT_RELEASE(props);
	RT_RELEASE(so);
	RT_RELEASE(rs);
	return rc;
}

int case_rt_basic(struct rt_ctx *c)
{
	UINT w = c->width, h = c->height, npix = w * h;
	UINT *px = (UINT *)calloc(npix, sizeof(UINT));
	struct rt_as_buf blas = { 0 }, tlas = { 0 };
	ID3D12Resource *vb = NULL, *inst_buf = NULL;
	char path[MAX_PATH];
	int rc = 1;

	if (!px || !c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0))
		goto out;
	if (rt_build_blas_tri(c, g_tri_center, 3, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb, &blas) ||
	    rt_build_tlas_1(c, ID3D12Resource_GetGPUVirtualAddress(blas.buf), 0, 0xFF, 0,
			    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &inst_buf, &tlas) ||
	    rt_run_basic_trace(c, ID3D12Resource_GetGPUVirtualAddress(tlas.buf), w, h, 0xFF, px))
		goto out;

	UINT hits = 0, misses = 0;
	for (UINT i = 0; i < npix; i++) {
		UINT r = px[i] & 255u;
		if (r <= 25) misses++; else hits++;
	}
	rt_out_path(c, "rt_basic", "ppm", path, sizeof(path));
	rt_write_ppm(path, w, h, px);
	rt_out_path(c, "rt_basic", "txt", path, sizeof(path));
	FILE *f = fopen(path, "w");
	if (f) {
		rt_print_env(&c->env, f);
		fprintf(f, "hits=%u\nmisses=%u\nresult=%s\n", hits, misses,
			(hits > 100 && misses > 100) ? "PASS" : "FAIL");
		fclose(f);
	}
	printf("  rt_basic: hits=%u misses=%u\n", hits, misses);
	rc = (hits > 100 && misses > 100) ? 0 : 1;
out:
	RT_RELEASE(inst_buf);
	RT_RELEASE(vb);
	rt_free_as(&tlas);
	rt_free_as(&blas);
	free(px);
	return rc;
}

int case_rt_anyhit(struct rt_ctx *c)
{
	static const float front_quad[18] = {
		-0.85f,  0.85f, 0.0f,   0.85f,  0.85f, 0.0f,   0.85f, -0.85f, 0.0f,
		-0.85f,  0.85f, 0.0f,   0.85f, -0.85f, 0.0f,  -0.85f, -0.85f, 0.0f,
	};
	static const float back_tri[9] = {
		 0.0f,  0.80f, 0.5f,
		 0.80f, -0.75f, 0.5f,
		-0.80f, -0.75f, 0.5f,
	};
	UINT w = c->width, h = c->height, npix = w * h;
	UINT *px = (UINT *)calloc(npix, sizeof(UINT));
	struct rt_as_buf blas0 = { 0 }, blas1 = { 0 }, tlas = { 0 };
	ID3D12Resource *vb0 = NULL, *vb1 = NULL, *inst_buf = NULL;
	ID3D12RootSignature *rs = NULL;
	ID3D12StateObject *so = NULL;
	ID3D12StateObjectProperties *props = NULL;
	ID3D12Resource *rg = NULL, *ms = NULL, *hg = NULL;
	char path[MAX_PATH];
	int rc = 1;

	if (!px || !c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0))
		goto out;
	if (rt_build_blas_tri(c, front_quad, 6, D3D12_RAYTRACING_GEOMETRY_FLAG_NONE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb0, &blas0) ||
	    rt_build_blas_tri(c, back_tri, 3, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb1, &blas1))
		goto out;

	D3D12_RAYTRACING_INSTANCE_DESC insts[2];
	memset(insts, 0, sizeof(insts));
	rt_set_identity_3x4(insts[0].Transform);
	insts[0].InstanceID = 0; insts[0].InstanceMask = 0xFF;
	insts[0].AccelerationStructure = ID3D12Resource_GetGPUVirtualAddress(blas0.buf);
	rt_set_identity_3x4(insts[1].Transform);
	insts[1].InstanceID = 1; insts[1].InstanceMask = 0xFF;
	insts[1].AccelerationStructure = ID3D12Resource_GetGPUVirtualAddress(blas1.buf);
	if (rt_build_tlas_n(c, insts, 2, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &inst_buf, &tlas))
		goto out;

	if (rt_make_global_rs(c, &rs))
		goto out;
	D3D12_EXPORT_DESC exps[4] = {
		{ L"RayGenFeat", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"MissFeat", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"AnyHitAlpha", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"ClosestHitAnyHit", NULL, D3D12_EXPORT_FLAG_NONE },
	};
	D3D12_DXIL_LIBRARY_DESC lib = { { rt_lib_features, sizeof(rt_lib_features) }, 4, exps };
	D3D12_HIT_GROUP_DESC hg_d = { L"HitAnyHit", D3D12_HIT_GROUP_TYPE_TRIANGLES, L"AnyHitAlpha", L"ClosestHitAnyHit", NULL };
	D3D12_RAYTRACING_SHADER_CONFIG sc = { 16, 8 };
	D3D12_RAYTRACING_PIPELINE_CONFIG pc = { 1 };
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

	const WCHAR *rg_n[1] = { L"RayGenFeat" }, *ms_n[1] = { L"MissFeat" }, *hg_n[1] = { L"HitAnyHit" };
	if (rt_fill_sbt(c, props, rg_n, NULL, 0, 1, &rg) ||
	    rt_fill_sbt(c, props, ms_n, NULL, 0, 1, &ms) ||
	    rt_fill_sbt(c, props, hg_n, NULL, 0, 1, &hg) ||
	    rt_dispatch_rays(c, so, rs, ID3D12Resource_GetGPUVirtualAddress(tlas.buf), rg, ms, 1, hg, 1, NULL, 0,
			     w, h, 0xFF, 0, "rt_anyhit", px))
		goto out;

	UINT red_front = 0, green_back = 0, miss = 0;
	for (UINT i = 0; i < npix; i++) {
		UINT r = px[i] & 255u, g = (px[i] >> 8) & 255u, b = (px[i] >> 16) & 255u;
		if (r > 180 && g < 100) red_front++;
		else if (g > 150) green_back++;
		else if (r < 40 && g < 40 && b < 60) miss++;
	}
	rt_out_path(c, "rt_anyhit", "ppm", path, sizeof(path));
	rt_write_ppm(path, w, h, px);
	rt_out_path(c, "rt_anyhit", "txt", path, sizeof(path));
	FILE *f = fopen(path, "w");
	if (f) {
		rt_print_env(&c->env, f);
		fprintf(f, "red_front=%u\ngreen_back=%u\nmiss=%u\nresult=%s\n", red_front, green_back, miss,
			(red_front > 100 && green_back > 100 && miss > 100) ? "PASS" : "FAIL");
		fclose(f);
	}
	printf("  rt_anyhit: front_red=%u back_green=%u miss=%u\n", red_front, green_back, miss);
	rc = (red_front > 100 && green_back > 100 && miss > 100) ? 0 : 1;
out:
	RT_RELEASE(hg); RT_RELEASE(ms); RT_RELEASE(rg);
	RT_RELEASE(props); RT_RELEASE(so); RT_RELEASE(rs);
	RT_RELEASE(inst_buf); RT_RELEASE(vb1); RT_RELEASE(vb0);
	rt_free_as(&tlas); rt_free_as(&blas1); rt_free_as(&blas0);
	free(px);
	return rc;
}

int case_rt_aabb(struct rt_ctx *c)
{
	static const D3D12_RAYTRACING_AABB aabbs[2] = {
		{ -0.80f, -0.37f, -0.42f,  0.04f,  0.47f,  0.42f },
		{  0.02f, -0.41f, -0.16f,  0.74f,  0.31f,  0.56f },
	};
	UINT w = c->width, h = c->height, npix = w * h;
	UINT *px = (UINT *)calloc(npix, sizeof(UINT));
	struct rt_as_buf blas = { 0 }, tlas = { 0 };
	ID3D12Resource *abuf = NULL, *inst_buf = NULL;
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	ID3D12RootSignature *rs = NULL;
	ID3D12StateObject *so = NULL;
	ID3D12StateObjectProperties *props = NULL;
	ID3D12Resource *rg = NULL, *ms = NULL, *hg = NULL;
	char path[MAX_PATH];
	int rc = 1;

	if (!px || !c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0))
		goto out;
	if (rt_upload(c, aabbs, sizeof(aabbs), &abuf))
		goto out;

	D3D12_RAYTRACING_GEOMETRY_DESC gd;
	memset(&gd, 0, sizeof(gd));
	gd.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_PROCEDURAL_PRIMITIVE_AABBS;
	gd.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
	gd.AABBs.AABBCount = 2;
	gd.AABBs.AABBs.StartAddress = ID3D12Resource_GetGPUVirtualAddress(abuf);
	gd.AABBs.AABBs.StrideInBytes = sizeof(D3D12_RAYTRACING_AABB);

	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in;
	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info;
	memset(&in, 0, sizeof(in));
	in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	in.NumDescs = 1;
	in.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
	in.pGeometryDescs = &gd;
	memset(&info, 0, sizeof(info));
	ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(c->dev5, &in, &info);
	if (!info.ResultDataMaxSizeInBytes || !info.ScratchDataSizeInBytes)
		goto out;

	blas.size = RT_ALIGN(info.ResultDataMaxSizeInBytes, 256);
	blas.scratch_size = RT_ALIGN(info.ScratchDataSizeInBytes, 256);
	if (rt_buf(c, &rt_default_heap, blas.size, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, &blas.buf) ||
	    rt_buf(c, &rt_default_heap, blas.scratch_size, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_COMMON, &blas.scratch) ||
	    rt_alloc_list(c, &alloc, &cl))
		goto out;

	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd;
	memset(&bd, 0, sizeof(bd));
	bd.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(blas.buf);
	bd.Inputs = in;
	bd.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(blas.scratch);
	ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &bd, 0, NULL);
	rt_uav_barrier(cl, blas.buf);
	if (rt_run_list(c, cl, "build_blas_aabb"))
		goto out;
	if (rt_build_tlas_1(c, ID3D12Resource_GetGPUVirtualAddress(blas.buf), 0, 0xFF, 0,
			    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &inst_buf, &tlas))
		goto out;

	if (rt_make_global_rs(c, &rs))
		goto out;
	D3D12_EXPORT_DESC exps[4] = {
		{ L"RayGenFeat", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"MissFeat", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"IntersectSphere", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"ClosestHitAABB", NULL, D3D12_EXPORT_FLAG_NONE },
	};
	D3D12_DXIL_LIBRARY_DESC lib = { { rt_lib_features, sizeof(rt_lib_features) }, 4, exps };
	D3D12_HIT_GROUP_DESC hg_d = { L"HitAABB", D3D12_HIT_GROUP_TYPE_PROCEDURAL_PRIMITIVE,
				      NULL, L"ClosestHitAABB", L"IntersectSphere" };
	D3D12_RAYTRACING_SHADER_CONFIG sc = { 16, 16 };
	D3D12_RAYTRACING_PIPELINE_CONFIG pc = { 1 };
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

	const WCHAR *rg_n[1] = { L"RayGenFeat" }, *ms_n[1] = { L"MissFeat" }, *hg_n[1] = { L"HitAABB" };
	if (rt_fill_sbt(c, props, rg_n, NULL, 0, 1, &rg) ||
	    rt_fill_sbt(c, props, ms_n, NULL, 0, 1, &ms) ||
	    rt_fill_sbt(c, props, hg_n, NULL, 0, 1, &hg) ||
	    rt_dispatch_rays(c, so, rs, ID3D12Resource_GetGPUVirtualAddress(tlas.buf), rg, ms, 1, hg, 1, NULL, 0,
			     w, h, 0xFF, 0, "rt_aabb", px))
		goto out;

	UINT blue_sph = 0, orange_sph = 0;
	for (UINT i = 0; i < npix; i++) {
		UINT r = px[i] & 255u, g = (px[i] >> 8) & 255u, b = (px[i] >> 16) & 255u;
		if (b > 90 && b > r + 40) blue_sph++;
		else if (r > 90 && r > b + 40 && g > 40) orange_sph++;
	}
	rt_out_path(c, "rt_aabb", "ppm", path, sizeof(path));
	rt_write_ppm(path, w, h, px);
	rt_out_path(c, "rt_aabb", "txt", path, sizeof(path));
	FILE *f = fopen(path, "w");
	if (f) {
		rt_print_env(&c->env, f);
		fprintf(f, "blue_sphere=%u\norange_sphere=%u\nresult=%s\n", blue_sph, orange_sph,
			(blue_sph > 80 && orange_sph > 80) ? "PASS" : "FAIL");
		fclose(f);
	}
	printf("  rt_aabb: blue_sphere=%u orange_sphere=%u\n", blue_sph, orange_sph);
	rc = (blue_sph > 80 && orange_sph > 80) ? 0 : 1;
out:
	RT_RELEASE(hg); RT_RELEASE(ms); RT_RELEASE(rg);
	RT_RELEASE(props); RT_RELEASE(so); RT_RELEASE(rs);
	RT_RELEASE(cl); RT_RELEASE(alloc);
	RT_RELEASE(inst_buf); RT_RELEASE(abuf);
	rt_free_as(&tlas); rt_free_as(&blas);
	free(px);
	return rc;
}

int case_rt_callable(struct rt_ctx *c)
{
	static const float two_tris[18] = {
		-0.45f,  0.65f, 0.0f,  -0.05f, -0.55f, 0.0f,  -0.85f, -0.55f, 0.0f,
		 0.45f,  0.65f, 0.0f,   0.85f, -0.55f, 0.0f,   0.05f, -0.55f, 0.0f,
	};
	UINT w = c->width, h = c->height, npix = w * h;
	UINT *px = (UINT *)calloc(npix, sizeof(UINT));
	struct rt_as_buf blas = { 0 }, tlas = { 0 };
	ID3D12Resource *vb = NULL, *inst_buf = NULL;
	ID3D12RootSignature *rs = NULL;
	ID3D12StateObject *so = NULL;
	ID3D12StateObjectProperties *props = NULL;
	ID3D12Resource *rg = NULL, *ms = NULL, *hg = NULL, *csbt = NULL;
	char path[MAX_PATH];
	int rc = 1;

	if (!px || !c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0))
		goto out;
	if (rt_build_blas_tri(c, two_tris, 6, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb, &blas) ||
	    rt_build_tlas_1(c, ID3D12Resource_GetGPUVirtualAddress(blas.buf), 0, 0xFF, 0,
			    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &inst_buf, &tlas) ||
	    rt_make_global_rs(c, &rs))
		goto out;

	D3D12_EXPORT_DESC exps[5] = {
		{ L"RayGenFeat", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"MissFeat", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"ClosestHitCallable", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"CallableStripe", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"CallableChecker", NULL, D3D12_EXPORT_FLAG_NONE },
	};
	D3D12_DXIL_LIBRARY_DESC lib = { { rt_lib_features, sizeof(rt_lib_features) }, 5, exps };
	D3D12_HIT_GROUP_DESC hg_d = { L"HitCallable", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"ClosestHitCallable", NULL };
	D3D12_RAYTRACING_SHADER_CONFIG sc = { 16, 8 };
	D3D12_RAYTRACING_PIPELINE_CONFIG pc = { 1 };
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

	const WCHAR *rg_n[1] = { L"RayGenFeat" }, *ms_n[1] = { L"MissFeat" }, *hg_n[1] = { L"HitCallable" };
	const WCHAR *call_n[2] = { L"CallableStripe", L"CallableChecker" };
	if (rt_fill_sbt(c, props, rg_n, NULL, 0, 1, &rg) ||
	    rt_fill_sbt(c, props, ms_n, NULL, 0, 1, &ms) ||
	    rt_fill_sbt(c, props, hg_n, NULL, 0, 1, &hg) ||
	    rt_fill_sbt(c, props, call_n, NULL, 0, 2, &csbt) ||
	    rt_dispatch_rays(c, so, rs, ID3D12Resource_GetGPUVirtualAddress(tlas.buf), rg, ms, 1, hg, 1, csbt, 2,
			     w, h, 0xFF, 0, "rt_callable", px))
		goto out;

	UINT left_red = 0, right_cyan = 0;
	for (UINT y = 0; y < h; y++) {
		for (UINT x = 0; x < w; x++) {
			UINT p = px[y * w + x];
			UINT r = p & 255u, g = (p >> 8) & 255u, b = (p >> 16) & 255u;
			if (x < w / 2 && r > 80 && r > g + 20) left_red++;
			if (x >= w / 2 && b > 90 && g > 50 && r < 80) right_cyan++;
		}
	}
	rt_out_path(c, "rt_callable", "ppm", path, sizeof(path));
	rt_write_ppm(path, w, h, px);
	rt_out_path(c, "rt_callable", "txt", path, sizeof(path));
	FILE *f = fopen(path, "w");
	if (f) {
		rt_print_env(&c->env, f);
		fprintf(f, "left_callable0=%u\nright_callable1=%u\nresult=%s\n", left_red, right_cyan,
			(left_red > 50 && right_cyan > 50) ? "PASS" : "FAIL");
		fclose(f);
	}
	printf("  rt_callable: left_c0=%u right_c1=%u\n", left_red, right_cyan);
	rc = (left_red > 50 && right_cyan > 50) ? 0 : 1;
out:
	RT_RELEASE(csbt); RT_RELEASE(hg); RT_RELEASE(ms); RT_RELEASE(rg);
	RT_RELEASE(props); RT_RELEASE(so); RT_RELEASE(rs);
	RT_RELEASE(inst_buf); RT_RELEASE(vb);
	rt_free_as(&tlas); rt_free_as(&blas);
	free(px);
	return rc;
}

int case_rt_local_rs(struct rt_ctx *c)
{
	UINT w = c->width, h = c->height, npix = w * h;
	UINT *px = (UINT *)calloc(npix, sizeof(UINT));
	struct rt_as_buf blas = { 0 }, tlas = { 0 };
	ID3D12Resource *vb = NULL, *inst_buf = NULL;
	ID3D12RootSignature *grs_o = NULL, *lrs_o = NULL;
	ID3D12StateObject *so = NULL;
	ID3D12StateObjectProperties *props = NULL;
	ID3D12Resource *rg = NULL, *ms = NULL, *hg = NULL;
	char path[MAX_PATH];
	int rc = 1;

	if (!px || !c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0))
		goto out;
	if (rt_build_blas_tri(c, g_tri_center, 3, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb, &blas))
		goto out;

	D3D12_RAYTRACING_INSTANCE_DESC insts[2];
	memset(insts, 0, sizeof(insts));
	rt_set_identity_3x4(insts[0].Transform);
	insts[0].Transform[0][0] = 0.55f; insts[0].Transform[1][1] = 0.70f; insts[0].Transform[0][3] = -0.45f;
	insts[0].InstanceID = 0; insts[0].InstanceMask = 0xFF; insts[0].InstanceContributionToHitGroupIndex = 0;
	insts[0].AccelerationStructure = ID3D12Resource_GetGPUVirtualAddress(blas.buf);

	rt_set_identity_3x4(insts[1].Transform);
	insts[1].Transform[0][0] = 0.55f; insts[1].Transform[1][1] = 0.70f; insts[1].Transform[0][3] = 0.45f;
	insts[1].InstanceID = 1; insts[1].InstanceMask = 0xFF; insts[1].InstanceContributionToHitGroupIndex = 1;
	insts[1].AccelerationStructure = ID3D12Resource_GetGPUVirtualAddress(blas.buf);
	if (rt_build_tlas_n(c, insts, 2, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &inst_buf, &tlas))
		goto out;

	if (rt_make_global_rs(c, &grs_o) || make_local_rs_tint(c, &lrs_o))
		goto out;

	D3D12_EXPORT_DESC exps[3] = {
		{ L"RayGenFeat", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"MissFeat", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"ClosestHitLocalRS", NULL, D3D12_EXPORT_FLAG_NONE },
	};
	D3D12_DXIL_LIBRARY_DESC lib = { { rt_lib_features, sizeof(rt_lib_features) }, 3, exps };
	D3D12_HIT_GROUP_DESC hg0 = { L"HitLocal0", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"ClosestHitLocalRS", NULL };
	D3D12_HIT_GROUP_DESC hg1 = { L"HitLocal1", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"ClosestHitLocalRS", NULL };
	D3D12_RAYTRACING_SHADER_CONFIG sc = { 16, 8 };
	D3D12_RAYTRACING_PIPELINE_CONFIG pc = { 1 };
	D3D12_GLOBAL_ROOT_SIGNATURE grs = { grs_o };
	D3D12_LOCAL_ROOT_SIGNATURE lrs = { lrs_o };
	const WCHAR *lrs_exports[2] = { L"HitLocal0", L"HitLocal1" };
	D3D12_STATE_SUBOBJECT subs[8];
	memset(subs, 0, sizeof(subs));
	subs[0].Type = D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY; subs[0].pDesc = &lib;
	subs[1].Type = D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP; subs[1].pDesc = &hg0;
	subs[2].Type = D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP; subs[2].pDesc = &hg1;
	subs[3].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG; subs[3].pDesc = &sc;
	subs[4].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG; subs[4].pDesc = &pc;
	subs[5].Type = D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE; subs[5].pDesc = &grs;
	subs[6].Type = D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE; subs[6].pDesc = &lrs;
	D3D12_SUBOBJECT_TO_EXPORTS_ASSOCIATION assoc = { &subs[6], 2, lrs_exports };
	subs[7].Type = D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION; subs[7].pDesc = &assoc;

	D3D12_STATE_OBJECT_DESC desc = { D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, 8, subs };
	if (FAILED(ID3D12Device5_CreateStateObject(c->dev5, &desc, &IID_ID3D12StateObject, (void **)&so)) ||
	    FAILED(ID3D12StateObject_QueryInterface(so, &IID_ID3D12StateObjectProperties, (void **)&props)))
		goto out;

	const float tint0[4] = { 0.95f, 0.15f, 0.15f, 1.0f };
	const float tint1[4] = { 0.15f, 0.92f, 0.25f, 1.0f };
	const WCHAR *rg_n[1] = { L"RayGenFeat" }, *ms_n[1] = { L"MissFeat" };
	const WCHAR *hg_n[2] = { L"HitLocal0", L"HitLocal1" };
	const void *hg_data[2] = { tint0, tint1 };
	if (rt_fill_sbt(c, props, rg_n, NULL, 0, 1, &rg) ||
	    rt_fill_sbt(c, props, ms_n, NULL, 0, 1, &ms) ||
	    rt_fill_sbt(c, props, hg_n, hg_data, sizeof(tint0), 2, &hg) ||
	    rt_dispatch_rays(c, so, grs_o, ID3D12Resource_GetGPUVirtualAddress(tlas.buf), rg, ms, 1, hg, 2, NULL, 0,
			     w, h, 0xFF, 0, "rt_local_rs", px))
		goto out;

	UINT left_red = 0, right_green = 0;
	for (UINT y = 0; y < h; y++) {
		for (UINT x = 0; x < w; x++) {
			UINT p = px[y * w + x];
			UINT r = p & 255u, g = (p >> 8) & 255u, b = (p >> 16) & 255u;
			if (x < w / 2 && r > 120 && r > g + 60 && r > b + 60) left_red++;
			if (x >= w / 2 && g > 120 && g > r + 60) right_green++;
		}
	}
	rt_out_path(c, "rt_local_rs", "ppm", path, sizeof(path));
	rt_write_ppm(path, w, h, px);
	rt_out_path(c, "rt_local_rs", "txt", path, sizeof(path));
	FILE *f = fopen(path, "w");
	if (f) {
		rt_print_env(&c->env, f);
		fprintf(f, "left_red=%u\nright_green=%u\nresult=%s\n", left_red, right_green,
			(left_red > 50 && right_green > 50) ? "PASS" : "FAIL");
		fclose(f);
	}
	printf("  rt_local_rs: left_red=%u right_green=%u\n", left_red, right_green);
	rc = (left_red > 50 && right_green > 50) ? 0 : 1;
out:
	RT_RELEASE(hg); RT_RELEASE(ms); RT_RELEASE(rg);
	RT_RELEASE(props); RT_RELEASE(so); RT_RELEASE(lrs_o); RT_RELEASE(grs_o);
	RT_RELEASE(inst_buf); RT_RELEASE(vb);
	rt_free_as(&tlas); rt_free_as(&blas);
	free(px);
	return rc;
}
