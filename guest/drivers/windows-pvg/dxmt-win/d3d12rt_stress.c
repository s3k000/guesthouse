// SPDX-License-Identifier: MIT
//
// Game-stress DXR correctness cases for d3d12rt:
//   - rt_many_hg:     200 hit groups + 200 SBT records with distinct local root data
//   - rt_many_inst:   1024 TLAS instances with distinct transforms and InstanceIDs
//   - rt_tex_sample:  unbounded bindless Texture2D[] SampleLevel in CH + alpha-textured AnyHit
//   - rt_async_multi: several DispatchRays per frame + async AS build/update on COMPUTE queue
//   - rt_big_payload: 80-byte payload preserved across callable + recursion depth 4

#include "d3d12rt.h"
#include "rt/rt_shaders.h"

/* Unit quad [0, 1] x [0, 1] at z = 0 (2 triangles, 6 vertices) */
static const float g_unit_quad[18] = {
	0.0f, 0.0f, 0.0f,  1.0f, 0.0f, 0.0f,  1.0f, 1.0f, 0.0f,
	0.0f, 0.0f, 0.0f,  1.0f, 1.0f, 0.0f,  0.0f, 1.0f, 0.0f,
};

/* Centered quad [-0.5, 0.5]^2 at z = 0 */
static const float g_center_quad[18] = {
	-0.5f, -0.5f, 0.0f,  0.5f, -0.5f, 0.0f,  0.5f,  0.5f, 0.0f,
	-0.5f, -0.5f, 0.0f,  0.5f,  0.5f, 0.0f, -0.5f,  0.5f, 0.0f,
};

static int cmp_u32(const void *a, const void *b)
{
	UINT ua = *(const UINT *)a, ub = *(const UINT *)b;
	return (ua > ub) - (ua < ub);
}

static UINT count_unique_colors(const UINT *px, UINT n)
{
	UINT *tmp = (UINT *)malloc((size_t)n * sizeof(UINT));
	if (!tmp || n == 0) {
		free(tmp);
		return 0;
	}
	memcpy(tmp, px, (size_t)n * sizeof(UINT));
	qsort(tmp, n, sizeof(UINT), cmp_u32);
	UINT uniq = 1;
	for (UINT i = 1; i < n; i++) {
		if (tmp[i] != tmp[i - 1])
			uniq++;
	}
	free(tmp);
	return uniq;
}

static void save_stress_out(struct rt_ctx *c, const char *name, UINT w, UINT h,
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
 * 1. rt_many_hg: 200 hit groups + 200 SBT records with distinct local data
 * ========================================================================= */
#define MANY_HG_COLS 20u
#define MANY_HG_ROWS 10u
#define MANY_HG_COUNT (MANY_HG_COLS * MANY_HG_ROWS)

int case_rt_many_hg(struct rt_ctx *c)
{
	const UINT w = 160, h = 80;
	ID3D12Resource *vb = NULL, *inst_buf = NULL, *rg = NULL, *ms = NULL, *hg = NULL;
	struct rt_as_buf blas = { 0 }, tlas = { 0 };
	ID3D12RootSignature *grs = NULL, *lrs = NULL;
	ID3D12StateObject *so = NULL;
	ID3D12StateObjectProperties *props = NULL;
	D3D12_RAYTRACING_INSTANCE_DESC *insts = NULL;
	D3D12_HIT_GROUP_DESC *hgs = NULL;
	D3D12_STATE_SUBOBJECT *subs = NULL;
	WCHAR (*hg_names)[16] = NULL;
	const WCHAR **hg_ptrs = NULL;
	float (*local_cols)[4] = NULL;
	const void **local_ptrs = NULL;
	UINT *px = NULL;
	int rc = 1;

	if (!c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0)) {
		printf("  FAIL: DXR not supported\n");
		return 1;
	}
	insts = (D3D12_RAYTRACING_INSTANCE_DESC *)calloc(MANY_HG_COUNT, sizeof(*insts));
	hgs = (D3D12_HIT_GROUP_DESC *)calloc(MANY_HG_COUNT, sizeof(*hgs));
	subs = (D3D12_STATE_SUBOBJECT *)calloc(MANY_HG_COUNT + 6, sizeof(*subs));
	hg_names = calloc(MANY_HG_COUNT, sizeof(*hg_names));
	hg_ptrs = (const WCHAR **)calloc(MANY_HG_COUNT, sizeof(*hg_ptrs));
	local_cols = calloc(MANY_HG_COUNT, sizeof(*local_cols));
	local_ptrs = (const void **)calloc(MANY_HG_COUNT, sizeof(*local_ptrs));
	px = (UINT *)calloc((size_t)w * h, sizeof(UINT));
	if (!insts || !hgs || !subs || !hg_names || !hg_ptrs || !local_cols || !local_ptrs || !px)
		goto out;

	if (rt_build_blas_tri(c, g_unit_quad, 6, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb, &blas))
		goto out;

	D3D12_GPU_VIRTUAL_ADDRESS blas_va = ID3D12Resource_GetGPUVirtualAddress(blas.buf);
	float cell_w = 1.90f / (float)MANY_HG_COLS;
	float cell_h = 1.80f / (float)MANY_HG_ROWS;
	for (UINT i = 0; i < MANY_HG_COUNT; i++) {
		UINT col = i % MANY_HG_COLS, row = i / MANY_HG_COLS;
		float sx = cell_w * 0.88f, sy = cell_h * 0.88f;
		float tx = -0.95f + (float)col * cell_w + cell_w * 0.06f;
		float ty = 0.90f - (float)(row + 1) * cell_h + cell_h * 0.06f;
		rt_set_identity_3x4(insts[i].Transform);
		insts[i].Transform[0][0] = sx;
		insts[i].Transform[1][1] = sy;
		insts[i].Transform[0][3] = tx;
		insts[i].Transform[1][3] = ty;
		insts[i].Transform[2][3] = 0.5f;
		insts[i].InstanceID = i;
		insts[i].InstanceMask = 0xFF;
		insts[i].InstanceContributionToHitGroupIndex = i;
		insts[i].AccelerationStructure = blas_va;
	}
	if (rt_build_tlas_n(c, insts, MANY_HG_COUNT, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE,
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

	D3D12_EXPORT_DESC exps[4] = {
		{ L"ManyHGRG", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"ManyHGMiss", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"ManyHGCH_A", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"ManyHGCH_B", NULL, D3D12_EXPORT_FLAG_NONE },
	};
	D3D12_DXIL_LIBRARY_DESC lib = { { rt_lib_stress, sizeof(rt_lib_stress) }, 4, exps };
	D3D12_RAYTRACING_SHADER_CONFIG sc = { 20, 8 };
	D3D12_RAYTRACING_PIPELINE_CONFIG pc = { 1 };
	D3D12_GLOBAL_ROOT_SIGNATURE gsub = { grs };
	D3D12_LOCAL_ROOT_SIGNATURE lsub = { lrs };

	UINT si = 0;
	subs[si].Type = D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY; subs[si++].pDesc = &lib;
	subs[si].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG; subs[si++].pDesc = &sc;
	subs[si].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG; subs[si++].pDesc = &pc;
	subs[si].Type = D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE; subs[si++].pDesc = &gsub;
	UINT lrs_idx = si;
	subs[si].Type = D3D12_STATE_SUBOBJECT_TYPE_LOCAL_ROOT_SIGNATURE; subs[si++].pDesc = &lsub;

	for (UINT i = 0; i < MANY_HG_COUNT; i++) {
		swprintf(hg_names[i], 16, L"HG_%03u", i);
		hg_ptrs[i] = hg_names[i];
		hgs[i].HitGroupExport = hg_names[i];
		hgs[i].Type = D3D12_HIT_GROUP_TYPE_TRIANGLES;
		hgs[i].ClosestHitShaderImport = (i & 1u) ? L"ManyHGCH_B" : L"ManyHGCH_A";
		subs[si].Type = D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP;
		subs[si++].pDesc = &hgs[i];
		local_cols[i][0] = 0.12f + 0.84f * (float)(i % MANY_HG_COLS) / (float)(MANY_HG_COLS - 1);
		local_cols[i][1] = 0.12f + 0.84f * (float)(i / MANY_HG_COLS) / (float)(MANY_HG_ROWS - 1);
		local_cols[i][2] = 0.15f + 0.75f * (float)((i * 37u) % 100u) / 99.0f;
		local_cols[i][3] = (float)i;
		local_ptrs[i] = local_cols[i];
	}
	D3D12_SUBOBJECT_TO_EXPORTS_ASSOCIATION assoc = { &subs[lrs_idx], MANY_HG_COUNT, hg_ptrs };
	subs[si].Type = D3D12_STATE_SUBOBJECT_TYPE_SUBOBJECT_TO_EXPORTS_ASSOCIATION;
	subs[si++].pDesc = &assoc;

	D3D12_STATE_OBJECT_DESC desc = { D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, si, subs };
	if (FAILED(ID3D12Device5_CreateStateObject(c->dev5, &desc, &IID_ID3D12StateObject, (void **)&so)) ||
	    FAILED(ID3D12StateObject_QueryInterface(so, &IID_ID3D12StateObjectProperties, (void **)&props))) {
		printf("  FAIL: CreateStateObject(rt_many_hg, 200 hit groups) failed\n");
		goto out;
	}
	const WCHAR *rg_n[1] = { L"ManyHGRG" }, *ms_n[1] = { L"ManyHGMiss" };
	if (rt_fill_sbt(c, props, rg_n, NULL, 0, 1, &rg) ||
	    rt_fill_sbt(c, props, ms_n, NULL, 0, 1, &ms) ||
	    rt_fill_sbt(c, props, hg_ptrs, local_ptrs, 16, MANY_HG_COUNT, &hg))
		goto out;

	if (rt_dispatch_rays(c, so, grs, ID3D12Resource_GetGPUVirtualAddress(tlas.buf),
			     rg, ms, 1, hg, MANY_HG_COUNT, NULL, 0,
			     w, h, 0xFF, 0, "rt_many_hg", px))
		goto out;

	UINT uniq = count_unique_colors(px, w * h);
	char sum[128];
	snprintf(sum, sizeof(sum), "hit_groups=%u unique_colors=%u", MANY_HG_COUNT, uniq);
	save_stress_out(c, "rt_many_hg", w, h, px, sum);
	printf("  rt_many_hg: %s\n", sum);
	if (uniq < 180) {
		printf("  FAIL: expected >=180 distinct material colors, got %u\n", uniq);
		goto out;
	}
	rc = 0;
out:
	free(px); free(local_ptrs); free(local_cols); free(hg_ptrs);
	free(hg_names); free(subs); free(hgs); free(insts);
	RT_RELEASE(hg); RT_RELEASE(ms); RT_RELEASE(rg);
	RT_RELEASE(props); RT_RELEASE(so); RT_RELEASE(lrs); RT_RELEASE(grs);
	RT_RELEASE(inst_buf); RT_RELEASE(vb);
	rt_free_as(&tlas); rt_free_as(&blas);
	return rc;
}

/* =========================================================================
 * 2. rt_many_inst: 1024 TLAS instances with distinct transforms & IDs
 * ========================================================================= */
#define MANY_INST_GRID 32u
#define MANY_INST_COUNT (MANY_INST_GRID * MANY_INST_GRID)

int case_rt_many_inst(struct rt_ctx *c)
{
	const UINT w = 128, h = 128;
	ID3D12Resource *vb = NULL, *inst_buf = NULL, *rg = NULL, *ms = NULL, *hg = NULL;
	struct rt_as_buf blas = { 0 }, tlas = { 0 };
	ID3D12RootSignature *grs = NULL;
	ID3D12StateObject *so = NULL;
	ID3D12StateObjectProperties *props = NULL;
	D3D12_RAYTRACING_INSTANCE_DESC *insts = NULL;
	UINT *px = NULL;
	int rc = 1;

	if (!c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0)) {
		printf("  FAIL: DXR not supported\n");
		return 1;
	}
	insts = (D3D12_RAYTRACING_INSTANCE_DESC *)calloc(MANY_INST_COUNT, sizeof(*insts));
	px = (UINT *)calloc((size_t)w * h, sizeof(UINT));
	if (!insts || !px)
		goto out;

	if (rt_build_blas_tri(c, g_unit_quad, 6, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb, &blas))
		goto out;

	D3D12_GPU_VIRTUAL_ADDRESS blas_va = ID3D12Resource_GetGPUVirtualAddress(blas.buf);
	float cell = 1.96f / (float)MANY_INST_GRID;
	for (UINT i = 0; i < MANY_INST_COUNT; i++) {
		UINT gx = i % MANY_INST_GRID, gy = i / MANY_INST_GRID;
		float s = cell * 0.85f;
		float tx = -0.98f + (float)gx * cell + cell * 0.075f;
		float ty = 0.98f - (float)(gy + 1) * cell + cell * 0.075f;
		rt_set_identity_3x4(insts[i].Transform);
		insts[i].Transform[0][0] = s;
		insts[i].Transform[1][1] = s;
		insts[i].Transform[0][3] = tx;
		insts[i].Transform[1][3] = ty;
		insts[i].Transform[2][3] = 0.25f + 0.01f * (float)((gx + gy) & 15u);
		insts[i].InstanceID = i;
		insts[i].InstanceMask = 0xFF;
		insts[i].AccelerationStructure = blas_va;
	}
	if (rt_build_tlas_n(c, insts, MANY_INST_COUNT,
			    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE,
			    &inst_buf, &tlas))
		goto out;

	if (rt_make_global_rs(c, &grs))
		goto out;
	D3D12_EXPORT_DESC exps[3] = {
		{ L"ManyInstRG", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"ManyInstMiss", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"ManyInstCH", NULL, D3D12_EXPORT_FLAG_NONE },
	};
	D3D12_DXIL_LIBRARY_DESC lib = { { rt_lib_stress, sizeof(rt_lib_stress) }, 3, exps };
	D3D12_HIT_GROUP_DESC hgd = { L"HitManyInst", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"ManyInstCH", NULL };
	D3D12_RAYTRACING_SHADER_CONFIG sc = { 20, 8 };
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
	    FAILED(ID3D12StateObject_QueryInterface(so, &IID_ID3D12StateObjectProperties, (void **)&props))) {
		printf("  FAIL: CreateStateObject(rt_many_inst) failed\n");
		goto out;
	}
	const WCHAR *rg_n[1] = { L"ManyInstRG" }, *ms_n[1] = { L"ManyInstMiss" }, *hg_n[1] = { L"HitManyInst" };
	if (rt_fill_sbt(c, props, rg_n, NULL, 0, 1, &rg) ||
	    rt_fill_sbt(c, props, ms_n, NULL, 0, 1, &ms) ||
	    rt_fill_sbt(c, props, hg_n, NULL, 0, 1, &hg))
		goto out;

	if (rt_dispatch_rays(c, so, grs, ID3D12Resource_GetGPUVirtualAddress(tlas.buf),
			     rg, ms, 1, hg, 1, NULL, 0, w, h, 0xFF, 0, "rt_many_inst", px))
		goto out;

	UINT uniq = count_unique_colors(px, w * h);
	char sum[128];
	snprintf(sum, sizeof(sum), "instances=%u unique_colors=%u", MANY_INST_COUNT, uniq);
	save_stress_out(c, "rt_many_inst", w, h, px, sum);
	printf("  rt_many_inst: %s\n", sum);
	if (uniq < 1000) {
		printf("  FAIL: expected >=1000 distinct instance colors, got %u\n", uniq);
		goto out;
	}
	rc = 0;
out:
	free(px); free(insts);
	RT_RELEASE(hg); RT_RELEASE(ms); RT_RELEASE(rg);
	RT_RELEASE(props); RT_RELEASE(so); RT_RELEASE(grs);
	RT_RELEASE(inst_buf); RT_RELEASE(vb);
	rt_free_as(&tlas); rt_free_as(&blas);
	return rc;
}

/* =========================================================================
 * 3. rt_tex_sample: bindless Texture2D[] SampleLevel in CH + alpha AnyHit
 * ========================================================================= */
static int create_test_tex2d(struct rt_ctx *c, UINT idx, ID3D12Resource **out)
{
	const UINT sz0 = 32, sz1 = 16;
	const UINT pitch0 = RT_ALIGN(sz0 * 4, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
	const UINT pitch1 = RT_ALIGN(sz1 * 4, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
	UINT64 stg_bytes = (UINT64)pitch0 * sz0 + (UINT64)pitch1 * sz1;
	ID3D12Resource *tex = NULL, *stg = NULL;
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	unsigned char *buf = (unsigned char *)calloc(1, (size_t)stg_bytes);
	int rc = 1;

	if (!buf)
		return 1;
	/* Mip 0 (32x32) */
	for (UINT y = 0; y < sz0; y++) {
		for (UINT x = 0; x < sz0; x++) {
			unsigned char *p = buf + (size_t)y * pitch0 + (size_t)x * 4;
			if (idx == 0) {
				bool ch = (((x >> 2) ^ (y >> 2)) & 1u) != 0;
				p[0] = ch ? 240 : 220; p[1] = ch ? 40 : 200; p[2] = 30; p[3] = 255;
			} else if (idx == 1) {
				bool st = (((x + y) >> 2) & 1u) != 0;
				p[0] = 30; p[1] = st ? 235 : 90; p[2] = st ? 60 : 225; p[3] = 255;
			} else if (idx == 2) {
				float dx = ((float)x + 0.5f) / (float)sz0 - 0.5f;
				float dy = ((float)y + 0.5f) / (float)sz0 - 0.5f;
				float d = fminf(sqrtf(dx * dx + dy * dy) * 2.0f, 1.0f);
				p[0] = (unsigned char)(40 + 200 * d);
				p[1] = (unsigned char)(70 + 110 * (1.0f - d));
				p[2] = (unsigned char)(235 - 90 * d);
				p[3] = 255;
			} else {
				/* Alpha-cutout ring: opaque annulus + border, transparent center & corners */
				float dx = ((float)x + 0.5f) / (float)sz0 - 0.5f;
				float dy = ((float)y + 0.5f) / (float)sz0 - 0.5f;
				float r = sqrtf(dx * dx + dy * dy);
				bool opaque = (r > 0.24f && r < 0.44f) || x < 2 || y < 2 || x >= sz0 - 2 || y >= sz0 - 2;
				p[0] = 235; p[1] = 175; p[2] = 35; p[3] = opaque ? 255 : 0;
			}
		}
	}
	/* Mip 1 (16x16): make tex[1] mip 1 clearly violet/emerald to verify SampleLevel lod=1.0 */
	unsigned char *m1 = buf + (size_t)pitch0 * sz0;
	for (UINT y = 0; y < sz1; y++) {
		for (UINT x = 0; x < sz1; x++) {
			unsigned char *p = m1 + (size_t)y * pitch1 + (size_t)x * 4;
			if (idx == 1) {
				bool ch = (((x >> 1) ^ (y >> 1)) & 1u) != 0;
				p[0] = ch ? 185 : 35; p[1] = ch ? 45 : 220; p[2] = ch ? 235 : 155; p[3] = 255;
			} else {
				memcpy(p, buf + (size_t)(y * 2) * pitch0 + (size_t)(x * 2) * 4, 4);
			}
		}
	}

	D3D12_RESOURCE_DESC td;
	memset(&td, 0, sizeof(td));
	td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	td.Width = sz0; td.Height = sz0;
	td.DepthOrArraySize = 1; td.MipLevels = 2;
	td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	td.SampleDesc.Count = 1;
	if (FAILED(ID3D12Device_CreateCommittedResource(c->dev, &rt_default_heap, D3D12_HEAP_FLAG_NONE,
							&td, D3D12_RESOURCE_STATE_COPY_DEST, NULL,
							&IID_ID3D12Resource, (void **)&tex)))
		goto out;
	if (rt_upload(c, buf, stg_bytes, &stg) || rt_alloc_list(c, &alloc, &cl))
		goto out;

	for (UINT mip = 0; mip < 2; mip++) {
		D3D12_TEXTURE_COPY_LOCATION dst = { 0 }, src = { 0 };
		dst.pResource = tex;
		dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		dst.SubresourceIndex = mip;
		src.pResource = stg;
		src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		src.PlacedFootprint.Offset = mip == 0 ? 0 : (UINT64)pitch0 * sz0;
		src.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		src.PlacedFootprint.Footprint.Width = mip == 0 ? sz0 : sz1;
		src.PlacedFootprint.Footprint.Height = mip == 0 ? sz0 : sz1;
		src.PlacedFootprint.Footprint.Depth = 1;
		src.PlacedFootprint.Footprint.RowPitch = mip == 0 ? pitch0 : pitch1;
		ID3D12GraphicsCommandList4_CopyTextureRegion(cl, &dst, 0, 0, 0, &src, NULL);
	}
	rt_transition(cl, tex, D3D12_RESOURCE_STATE_COPY_DEST,
		      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
	if (rt_run_list(c, cl, "upload_tex2d"))
		goto out;
	*out = tex;
	tex = NULL;
	rc = 0;
out:
	free(buf);
	RT_RELEASE(cl); RT_RELEASE(alloc); RT_RELEASE(stg); RT_RELEASE(tex);
	return rc;
}

int case_rt_tex_sample(struct rt_ctx *c)
{
	const UINT w = 128, h = 128;
	ID3D12Resource *tex[4] = { NULL, NULL, NULL, NULL };
	ID3D12Resource *vb_op = NULL, *vb_no = NULL, *inst_buf = NULL, *out_buf = NULL;
	ID3D12Resource *rg = NULL, *ms = NULL, *hg = NULL;
	struct rt_as_buf blas_op = { 0 }, blas_no = { 0 }, tlas = { 0 };
	ID3D12DescriptorHeap *srv_heap = NULL, *samp_heap = NULL;
	ID3D12RootSignature *grs = NULL;
	ID3D12StateObject *so = NULL;
	ID3D12StateObjectProperties *props = NULL;
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	UINT *px = (UINT *)calloc((size_t)w * h, sizeof(UINT));
	int rc = 1;

	if (!px || !c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0)) {
		printf("  FAIL: DXR not supported\n");
		goto out;
	}
	for (UINT i = 0; i < 4; i++) {
		if (create_test_tex2d(c, i, &tex[i]))
			goto out;
	}
	if (rt_build_blas_tri(c, g_unit_quad, 6, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb_op, &blas_op) ||
	    rt_build_blas_tri(c, g_unit_quad, 6, D3D12_RAYTRACING_GEOMETRY_FLAG_NONE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb_no, &blas_no))
		goto out;

	/* 4 quadrant quads + 1 opaque back quad behind the alpha-cutout bottom-right quad */
	D3D12_RAYTRACING_INSTANCE_DESC insts[5];
	memset(insts, 0, sizeof(insts));
	const float pos[5][3] = {
		{ -0.94f,  0.04f, 0.5f }, /* top-left: tex[0] mip 0 */
		{  0.04f,  0.04f, 0.5f }, /* top-right: tex[1] mip 1 */
		{ -0.94f, -0.94f, 0.5f }, /* bottom-left: tex[2] mip 0 */
		{  0.04f, -0.94f, 0.4f }, /* bottom-right front: alpha-cutout tex[3] (HG 1) */
		{  0.04f, -0.94f, 1.2f }, /* bottom-right back: opaque tex[0] tinted cyan (HG 0) */
	};
	for (UINT i = 0; i < 5; i++) {
		rt_set_identity_3x4(insts[i].Transform);
		insts[i].Transform[0][0] = 0.90f;
		insts[i].Transform[1][1] = 0.90f;
		insts[i].Transform[0][3] = pos[i][0];
		insts[i].Transform[1][3] = pos[i][1];
		insts[i].Transform[2][3] = pos[i][2];
		insts[i].InstanceID = i;
		insts[i].InstanceMask = 0xFF;
		insts[i].InstanceContributionToHitGroupIndex = (i == 3) ? 1u : 0u;
		insts[i].AccelerationStructure = ID3D12Resource_GetGPUVirtualAddress(
			i == 3 ? blas_no.buf : blas_op.buf);
	}
	if (rt_build_tlas_n(c, insts, 5, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE,
			    &inst_buf, &tlas))
		goto out;

	/* Shader-visible bindless SRV heap + Sampler heap */
	D3D12_DESCRIPTOR_HEAP_DESC shd = {
		D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0
	};
	D3D12_DESCRIPTOR_HEAP_DESC smd = {
		D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0
	};
	if (FAILED(ID3D12Device_CreateDescriptorHeap(c->dev, &shd, &IID_ID3D12DescriptorHeap, (void **)&srv_heap)) ||
	    FAILED(ID3D12Device_CreateDescriptorHeap(c->dev, &smd, &IID_ID3D12DescriptorHeap, (void **)&samp_heap)))
		goto out;

	D3D12_CPU_DESCRIPTOR_HANDLE srv_cpu = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(srv_heap);
	UINT srv_inc = ID3D12Device_GetDescriptorHandleIncrementSize(c->dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	for (UINT i = 0; i < 4; i++) {
		D3D12_SHADER_RESOURCE_VIEW_DESC sv;
		memset(&sv, 0, sizeof(sv));
		sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		sv.Texture2D.MipLevels = 2;
		D3D12_CPU_DESCRIPTOR_HANDLE dst = { srv_cpu.ptr + (SIZE_T)i * srv_inc };
		ID3D12Device_CreateShaderResourceView(c->dev, tex[i], &sv, dst);
	}
	D3D12_SAMPLER_DESC sd;
	memset(&sd, 0, sizeof(sd));
	sd.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
	sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
	sd.MaxLOD = 4.0f;
	ID3D12Device_CreateSampler(c->dev, &sd,
				   ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(samp_heap));

	/* Root signature with unbounded bindless SRV table (space1) + sampler table (s0) */
	D3D12_DESCRIPTOR_RANGE r_srv = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0, 1, 0 };
	D3D12_DESCRIPTOR_RANGE r_smp = { D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 0, 0, 0 };
	D3D12_ROOT_PARAMETER rp[5];
	memset(rp, 0, sizeof(rp));
	rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV; rp[0].Descriptor.ShaderRegister = 0;
	rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV; rp[1].Descriptor.ShaderRegister = 0;
	rp[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; rp[2].Constants.Num32BitValues = 4;
	rp[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	rp[3].DescriptorTable.NumDescriptorRanges = 1; rp[3].DescriptorTable.pDescriptorRanges = &r_srv;
	rp[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	rp[4].DescriptorTable.NumDescriptorRanges = 1; rp[4].DescriptorTable.pDescriptorRanges = &r_smp;
	if (rt_make_rs(c, rp, 5, D3D12_ROOT_SIGNATURE_FLAG_NONE, &grs))
		goto out;

	D3D12_EXPORT_DESC exps[4] = {
		{ L"TexRG", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"TexMiss", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"TexCH", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"TexAH", NULL, D3D12_EXPORT_FLAG_NONE },
	};
	D3D12_DXIL_LIBRARY_DESC lib = { { rt_lib_tex, sizeof(rt_lib_tex) }, 4, exps };
	D3D12_HIT_GROUP_DESC hg0 = { L"HitTexOpaque", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"TexCH", NULL };
	D3D12_HIT_GROUP_DESC hg1 = { L"HitTexAlpha", D3D12_HIT_GROUP_TYPE_TRIANGLES, L"TexAH", L"TexCH", NULL };
	D3D12_RAYTRACING_SHADER_CONFIG sc = { 24, 8 };
	D3D12_RAYTRACING_PIPELINE_CONFIG pc = { 1 };
	D3D12_GLOBAL_ROOT_SIGNATURE gsub = { grs };
	D3D12_STATE_SUBOBJECT subs[6] = {
		{ D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &lib },
		{ D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &hg0 },
		{ D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &hg1 },
		{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &sc },
		{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pc },
		{ D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &gsub },
	};
	D3D12_STATE_OBJECT_DESC desc = { D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, 6, subs };
	if (FAILED(ID3D12Device5_CreateStateObject(c->dev5, &desc, &IID_ID3D12StateObject, (void **)&so)) ||
	    FAILED(ID3D12StateObject_QueryInterface(so, &IID_ID3D12StateObjectProperties, (void **)&props))) {
		printf("  FAIL: CreateStateObject(rt_tex_sample) failed\n");
		goto out;
	}
	const WCHAR *rg_n[1] = { L"TexRG" }, *ms_n[1] = { L"TexMiss" };
	const WCHAR *hg_n[2] = { L"HitTexOpaque", L"HitTexAlpha" };
	if (rt_fill_sbt(c, props, rg_n, NULL, 0, 1, &rg) ||
	    rt_fill_sbt(c, props, ms_n, NULL, 0, 1, &ms) ||
	    rt_fill_sbt(c, props, hg_n, NULL, 0, 2, &hg))
		goto out;

	if (rt_buf(c, &rt_default_heap, (UINT64)w * h * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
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
	ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(
		cl, 3, ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(srv_heap));
	ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(
		cl, 4, ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(samp_heap));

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
	if (rt_run_list(c, cl, "rt_tex_sample") ||
	    rt_readback(c, out_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, (UINT64)w * h * 4, px))
		goto out;

	/* Verify bottom-right quadrant has both gold alpha-ring pixels and cyan-tinted back pixels */
	UINT ring_px = 0, hole_px = 0, mip1_purple_px = 0;
	for (UINT y = 0; y < h; y++) {
		for (UINT x = 0; x < w; x++) {
			UINT p = px[y * w + x];
			UINT r = p & 255u, g = (p >> 8) & 255u, b = (p >> 16) & 255u;
			if (x > w / 2 + 8 && y < h / 2 - 8 && r > 120 && b > 170)
				mip1_purple_px++;
			if (x > w / 2 + 8 && y > h / 2 + 8) {
				if (r > 200 && g > 140 && b < 80) ring_px++;
				if (b < 80 && g > 130 && r < 140) hole_px++;
			}
		}
	}
	char sum[128];
	snprintf(sum, sizeof(sum), "mip1_purple=%u alpha_ring=%u alpha_hole_back=%u unique=%u",
		 mip1_purple_px, ring_px, hole_px, count_unique_colors(px, w * h));
	save_stress_out(c, "rt_tex_sample", w, h, px, sum);
	printf("  rt_tex_sample: %s\n", sum);
	if (mip1_purple_px < 100 || ring_px < 200 || hole_px < 100) {
		printf("  FAIL: bindless SampleLevel / alpha AnyHit pixel counts too low\n");
		goto out;
	}
	rc = 0;
out:
	free(px);
	RT_RELEASE(cl); RT_RELEASE(alloc); RT_RELEASE(out_buf);
	RT_RELEASE(hg); RT_RELEASE(ms); RT_RELEASE(rg);
	RT_RELEASE(props); RT_RELEASE(so); RT_RELEASE(grs);
	RT_RELEASE(samp_heap); RT_RELEASE(srv_heap);
	RT_RELEASE(inst_buf); RT_RELEASE(vb_no); RT_RELEASE(vb_op);
	rt_free_as(&tlas); rt_free_as(&blas_no); rt_free_as(&blas_op);
	for (UINT i = 0; i < 4; i++) RT_RELEASE(tex[i]);
	return rc;
}

/* =========================================================================
 * 4. rt_async_multi: several DispatchRays/frame + async AS build on COMPUTE
 * ========================================================================= */
int case_rt_async_multi(struct rt_ctx *c)
{
	const UINT w = 128, h = 128;
	ID3D12CommandQueue *comp_q = NULL;
	ID3D12CommandAllocator *comp_alloc = NULL, *dir_alloc = NULL;
	ID3D12GraphicsCommandList4 *comp_cl = NULL, *dir_cl = NULL;
	ID3D12Fence *async_fence = NULL;
	ID3D12Resource *vb_a = NULL, *vb_b = NULL, *inst_a = NULL, *inst_b = NULL;
	ID3D12Resource *out_buf = NULL, *rg = NULL, *ms = NULL, *hg = NULL;
	struct rt_as_buf blas_a = { 0 }, blas_b = { 0 }, tlas_a = { 0 }, tlas_b = { 0 };
	ID3D12RootSignature *grs = NULL;
	ID3D12StateObject *so = NULL;
	ID3D12StateObjectProperties *props = NULL;
	UINT *px = (UINT *)calloc((size_t)w * h, sizeof(UINT));
	int rc = 1;

	if (!px || !c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0)) {
		printf("  FAIL: DXR not supported\n");
		goto out;
	}
	D3D12_COMMAND_QUEUE_DESC cqd = { D3D12_COMMAND_LIST_TYPE_COMPUTE, 0, 0, 0 };
	if (FAILED(ID3D12Device_CreateCommandQueue(c->dev, &cqd, &IID_ID3D12CommandQueue, (void **)&comp_q)) ||
	    FAILED(ID3D12Device_CreateCommandAllocator(c->dev, D3D12_COMMAND_LIST_TYPE_COMPUTE,
						       &IID_ID3D12CommandAllocator, (void **)&comp_alloc)) ||
	    FAILED(ID3D12Device_CreateCommandList(c->dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, comp_alloc, NULL,
						  &IID_ID3D12GraphicsCommandList4, (void **)&comp_cl)) ||
	    FAILED(ID3D12Device_CreateFence(c->dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&async_fence))) {
		printf("  FAIL: compute queue / fence creation failed\n");
		goto out;
	}
	ID3D12GraphicsCommandList4_Close(comp_cl);

	/* Static TLAS A on direct queue (red quad) */
	if (rt_build_blas_tri(c, g_center_quad, 6, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb_a, &blas_a) ||
	    rt_build_tlas_1(c, ID3D12Resource_GetGPUVirtualAddress(blas_a.buf), 0, 0xFF, 0,
			    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &inst_a, &tlas_a))
		goto out;

	/* Prepare AS B (built & updated asynchronously on COMPUTE queue) */
	if (rt_upload(c, g_center_quad, sizeof(g_center_quad), &vb_b))
		goto out;
	D3D12_RAYTRACING_GEOMETRY_DESC gb;
	memset(&gb, 0, sizeof(gb));
	gb.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
	gb.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
	gb.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
	gb.Triangles.VertexCount = 6;
	gb.Triangles.VertexBuffer.StartAddress = ID3D12Resource_GetGPUVirtualAddress(vb_b);
	gb.Triangles.VertexBuffer.StrideInBytes = 12;

	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in_bb = { 0 }, in_tb = { 0 };
	in_bb.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	in_bb.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
	in_bb.NumDescs = 1; in_bb.pGeometryDescs = &gb;
	in_tb.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
	in_tb.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
	in_tb.NumDescs = 2;
	if (rt_bench_alloc_as(c, &in_bb, &blas_b) || rt_bench_alloc_as(c, &in_tb, &tlas_b))
		goto out;

	D3D12_RAYTRACING_INSTANCE_DESC ib[2];
	memset(ib, 0, sizeof(ib));
	rt_set_identity_3x4(ib[0].Transform);
	ib[0].Transform[0][0] = 0.70f; ib[0].Transform[1][1] = 0.70f;
	ib[0].Transform[0][3] = -0.35f; ib[0].Transform[1][3] = 0.25f; ib[0].Transform[2][3] = 0.4f;
	ib[0].InstanceID = 1; ib[0].InstanceMask = 0xFF;
	ib[0].AccelerationStructure = ID3D12Resource_GetGPUVirtualAddress(blas_b.buf);
	rt_set_identity_3x4(ib[1].Transform);
	ib[1].Transform[0][0] = 0.65f; ib[1].Transform[1][1] = 0.65f;
	ib[1].Transform[0][3] = 0.35f; ib[1].Transform[1][3] = -0.25f; ib[1].Transform[2][3] = 0.6f;
	ib[1].InstanceID = 2; ib[1].InstanceMask = 0xFF;
	ib[1].AccelerationStructure = ID3D12Resource_GetGPUVirtualAddress(blas_b.buf);
	if (rt_upload(c, ib, sizeof(ib), &inst_b))
		goto out;
	in_tb.InstanceDescs = ID3D12Resource_GetGPUVirtualAddress(inst_b);

	if (rt_make_global_rs(c, &grs))
		goto out;
	D3D12_EXPORT_DESC exps[3] = {
		{ L"MultiPassRG", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"MultiPassMiss", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"MultiPassCH", NULL, D3D12_EXPORT_FLAG_NONE },
	};
	D3D12_DXIL_LIBRARY_DESC lib = { { rt_lib_stress, sizeof(rt_lib_stress) }, 3, exps };
	D3D12_HIT_GROUP_DESC hgd = { L"HitMulti", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"MultiPassCH", NULL };
	D3D12_RAYTRACING_SHADER_CONFIG sc = { 20, 8 };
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
	const WCHAR *rg_n[1] = { L"MultiPassRG" }, *ms_n[1] = { L"MultiPassMiss" }, *hg_n[1] = { L"HitMulti" };
	if (rt_fill_sbt(c, props, rg_n, NULL, 0, 1, &rg) ||
	    rt_fill_sbt(c, props, ms_n, NULL, 0, 1, &ms) ||
	    rt_fill_sbt(c, props, hg_n, NULL, 0, 1, &hg) ||
	    rt_buf(c, &rt_default_heap, (UINT64)w * h * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &out_buf) ||
	    rt_alloc_list(c, &dir_alloc, &dir_cl))
		goto out;
	ID3D12GraphicsCommandList4_Close(dir_cl);

	/* 3 frames: frame 0 builds AS B on compute queue, frames 1..2 refit AS B on compute queue */
	UINT64 async_val = 0;
	for (UINT fr = 0; fr < 3; fr++) {
		if (fr > 0) {
			float *vp = NULL;
			ID3D12Resource_Map(vb_b, 0, NULL, (void **)&vp);
			for (UINT k = 0; k < 6; k++) {
				vp[k * 3 + 0] = g_center_quad[k * 3 + 0] + 0.05f * (float)fr;
				vp[k * 3 + 1] = g_center_quad[k * 3 + 1] - 0.04f * (float)fr;
				vp[k * 3 + 2] = 0.0f;
			}
			ID3D12Resource_Unmap(vb_b, 0, NULL);
		}
		ID3D12CommandAllocator_Reset(comp_alloc);
		ID3D12GraphicsCommandList4_Reset(comp_cl, comp_alloc, NULL);
		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd = { 0 }, td = { 0 };
		bd.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(blas_b.buf);
		bd.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(blas_b.scratch);
		bd.Inputs = in_bb;
		if (fr > 0) {
			bd.SourceAccelerationStructureData = bd.DestAccelerationStructureData;
			bd.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
		}
		ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(comp_cl, &bd, 0, NULL);
		rt_uav_barrier(comp_cl, blas_b.buf);

		td.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(tlas_b.buf);
		td.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(tlas_b.scratch);
		td.Inputs = in_tb;
		if (fr > 0) {
			td.SourceAccelerationStructureData = td.DestAccelerationStructureData;
			td.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
		}
		ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(comp_cl, &td, 0, NULL);
		rt_uav_barrier(comp_cl, tlas_b.buf);
		ID3D12GraphicsCommandList4_Close(comp_cl);
		ID3D12CommandList *clists[1] = { (ID3D12CommandList *)comp_cl };
		ID3D12CommandQueue_ExecuteCommandLists(comp_q, 1, clists);
		ID3D12CommandQueue_Signal(comp_q, async_fence, ++async_val);

		/* Direct queue waits for async compute queue fence, then issues 3 DispatchRays */
		ID3D12CommandQueue_Wait(c->queue, async_fence, async_val);
		ID3D12CommandAllocator_Reset(dir_alloc);
		ID3D12GraphicsCommandList4_Reset(dir_cl, dir_alloc, NULL);
		ID3D12GraphicsCommandList4_SetPipelineState1(dir_cl, so);
		ID3D12GraphicsCommandList4_SetComputeRootSignature(dir_cl, grs);
		ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(dir_cl, 1, ID3D12Resource_GetGPUVirtualAddress(out_buf));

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

		for (UINT pass = 0; pass < 3; pass++) {
			UINT cb[4] = { w, h, 0xFF, pass };
			D3D12_GPU_VIRTUAL_ADDRESS tva = ID3D12Resource_GetGPUVirtualAddress(
				pass == 1 ? tlas_b.buf : tlas_a.buf);
			ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(dir_cl, 0, tva);
			ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(dir_cl, 2, 4, cb, 0);
			ID3D12GraphicsCommandList4_DispatchRays(dir_cl, &dr);
			rt_uav_barrier(dir_cl, out_buf);
		}
		if (rt_run_list(c, dir_cl, "rt_async_multi"))
			goto out;
	}
	if (rt_readback(c, out_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, (UINT64)w * h * 4, px))
		goto out;

	UINT red_px = 0, green_px = 0, blue_px = 0;
	for (UINT i = 0; i < w * h; i++) {
		UINT r = px[i] & 255u, g = (px[i] >> 8) & 255u, b = (px[i] >> 16) & 255u;
		if (r > 130 && g < 90 && b < 90) red_px++;
		if (g > 130 && r < 110) green_px++;
		if (b > 150 && g > 80 && r < 110) blue_px++;
	}
	char sum[128];
	snprintf(sum, sizeof(sum), "frames=3 dispatches_per_frame=3 red=%u async_green=%u async_blue=%u",
		 red_px, green_px, blue_px);
	save_stress_out(c, "rt_async_multi", w, h, px, sum);
	printf("  rt_async_multi: %s\n", sum);
	if (red_px < 100 || green_px < 200 || blue_px < 200) {
		printf("  FAIL: missing pass contribution (red=%u green=%u blue=%u)\n", red_px, green_px, blue_px);
		goto out;
	}
	rc = 0;
out:
	free(px);
	RT_RELEASE(dir_cl); RT_RELEASE(dir_alloc);
	RT_RELEASE(comp_cl); RT_RELEASE(comp_alloc);
	RT_RELEASE(async_fence); RT_RELEASE(comp_q);
	RT_RELEASE(out_buf); RT_RELEASE(hg); RT_RELEASE(ms); RT_RELEASE(rg);
	RT_RELEASE(props); RT_RELEASE(so); RT_RELEASE(grs);
	RT_RELEASE(inst_b); RT_RELEASE(inst_a); RT_RELEASE(vb_b); RT_RELEASE(vb_a);
	rt_free_as(&tlas_b); rt_free_as(&tlas_a); rt_free_as(&blas_b); rt_free_as(&blas_a);
	return rc;
}

/* =========================================================================
 * 5. rt_big_payload: 80-byte payload across callable + recursion depth 4
 * ========================================================================= */
int case_rt_big_payload(struct rt_ctx *c)
{
	const UINT w = c->width, h = c->height;
	ID3D12Resource *vb = NULL, *inst_buf = NULL, *rg = NULL, *ms = NULL, *hg = NULL, *call = NULL;
	struct rt_as_buf blas = { 0 }, tlas = { 0 };
	ID3D12RootSignature *grs = NULL;
	ID3D12StateObject *so = NULL;
	ID3D12StateObjectProperties *props = NULL;
	UINT *px = (UINT *)calloc((size_t)w * h, sizeof(UINT));
	int rc = 1;

	if (!px || !c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0)) {
		printf("  FAIL: DXR not supported\n");
		goto out;
	}
	if (rt_build_blas_tri(c, g_center_quad, 6, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb, &blas))
		goto out;

	/* 4 staggered planes at Z=0.5..3.5 so recursion depth 1..4 hits distinct layers */
	D3D12_RAYTRACING_INSTANCE_DESC insts[4];
	memset(insts, 0, sizeof(insts));
	D3D12_GPU_VIRTUAL_ADDRESS blas_va = ID3D12Resource_GetGPUVirtualAddress(blas.buf);
	const float cfg[4][4] = {
		{ 1.40f, -0.15f,  0.15f, 0.5f },
		{ 1.35f,  0.00f,  0.05f, 1.5f },
		{ 1.30f,  0.15f, -0.05f, 2.5f },
		{ 1.25f,  0.25f, -0.15f, 3.5f },
	};
	for (UINT i = 0; i < 4; i++) {
		rt_set_identity_3x4(insts[i].Transform);
		insts[i].Transform[0][0] = cfg[i][0];
		insts[i].Transform[1][1] = cfg[i][0];
		insts[i].Transform[0][3] = cfg[i][1];
		insts[i].Transform[1][3] = cfg[i][2];
		insts[i].Transform[2][3] = cfg[i][3];
		insts[i].InstanceID = i;
		insts[i].InstanceMask = 0xFF;
		insts[i].AccelerationStructure = blas_va;
	}
	if (rt_build_tlas_n(c, insts, 4, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE,
			    &inst_buf, &tlas))
		goto out;

	if (rt_make_global_rs(c, &grs))
		goto out;
	D3D12_EXPORT_DESC exps[4] = {
		{ L"BigPayloadRG", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"BigPayloadMiss", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"BigPayloadCH", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"BigPayloadCall", NULL, D3D12_EXPORT_FLAG_NONE },
	};
	D3D12_DXIL_LIBRARY_DESC lib = { { rt_lib_stress, sizeof(rt_lib_stress) }, 4, exps };
	D3D12_HIT_GROUP_DESC hgd = { L"HitBigPayload", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"BigPayloadCH", NULL };
	D3D12_RAYTRACING_SHADER_CONFIG sc = { 80, 8 };
	D3D12_RAYTRACING_PIPELINE_CONFIG pc = { 4 };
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
	    FAILED(ID3D12StateObject_QueryInterface(so, &IID_ID3D12StateObjectProperties, (void **)&props))) {
		printf("  FAIL: CreateStateObject(rt_big_payload, 80B, depth=4) failed\n");
		goto out;
	}
	const WCHAR *rg_n[1] = { L"BigPayloadRG" }, *ms_n[1] = { L"BigPayloadMiss" };
	const WCHAR *hg_n[1] = { L"HitBigPayload" }, *cl_n[1] = { L"BigPayloadCall" };
	if (rt_fill_sbt(c, props, rg_n, NULL, 0, 1, &rg) ||
	    rt_fill_sbt(c, props, ms_n, NULL, 0, 1, &ms) ||
	    rt_fill_sbt(c, props, hg_n, NULL, 0, 1, &hg) ||
	    rt_fill_sbt(c, props, cl_n, NULL, 0, 1, &call))
		goto out;

	if (rt_dispatch_rays(c, so, grs, ID3D12Resource_GetGPUVirtualAddress(tlas.buf),
			     rg, ms, 1, hg, 1, call, 1, w, h, 0xFF, 4, "rt_big_payload", px))
		goto out;

	UINT bad_px = 0, uniq = count_unique_colors(px, w * h);
	for (UINT i = 0; i < w * h; i++) {
		UINT r = px[i] & 255u, g = (px[i] >> 8) & 255u, b = (px[i] >> 16) & 255u;
		if (r > 240 && g < 15 && b > 240)
			bad_px++;
	}
	char sum[128];
	snprintf(sum, sizeof(sum), "payload_bytes=80 depth=4 bad_checksum_px=%u unique_colors=%u",
		 bad_px, uniq);
	save_stress_out(c, "rt_big_payload", w, h, px, sum);
	printf("  rt_big_payload: %s\n", sum);
	if (bad_px > 0 || uniq < 4) {
		printf("  FAIL: 80-byte payload corruption or missing layers (bad=%u uniq=%u)\n", bad_px, uniq);
		goto out;
	}
	rc = 0;
out:
	free(px);
	RT_RELEASE(call); RT_RELEASE(hg); RT_RELEASE(ms); RT_RELEASE(rg);
	RT_RELEASE(props); RT_RELEASE(so); RT_RELEASE(grs);
	RT_RELEASE(inst_buf); RT_RELEASE(vb);
	rt_free_as(&tlas); rt_free_as(&blas);
	return rc;
}
