// SPDX-License-Identifier: MIT
//
// Acceleration structure helpers and cases for d3d12rt:
//   - caps: DXR tier, shader model, feature level, prebuild info matrix
//   - as_build: 1-triangle BLAS + compacted/current postbuild size + 1-instance TLAS
//   - as_update_compact: BLAS/TLAS build, in-place PERFORM_UPDATE, COMPACT copy + trace check
//   - rt_vformats: all mandatory DXR vertex formats (+ optional formats), index modes, Transform3x4

#include "d3d12rt.h"

void rt_set_identity_3x4(FLOAT m[3][4])
{
	memset(m, 0, sizeof(FLOAT) * 12);
	m[0][0] = 1.0f;
	m[1][1] = 1.0f;
	m[2][2] = 1.0f;
}

void rt_free_as(struct rt_as_buf *as)
{
	RT_RELEASE(as->buf);
	RT_RELEASE(as->scratch);
	memset(as, 0, sizeof(*as));
}

int rt_build_blas_tri(struct rt_ctx *c, const float *verts, UINT vcount,
		      D3D12_RAYTRACING_GEOMETRY_FLAGS gflags,
		      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS bflags,
		      ID3D12Resource **vb_out, struct rt_as_buf *as_out)
{
	D3D12_RAYTRACING_GEOMETRY_DESC gd;
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs;
	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info;
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd;
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	ID3D12Resource *vb = NULL;
	int rc = 1;

	memset(as_out, 0, sizeof(*as_out));
	if (!c->dev5) {
		printf("  FAIL: ID3D12Device5 unavailable\n");
		return 1;
	}
	if (rt_upload(c, verts, (UINT64)vcount * 3 * sizeof(float), &vb))
		return 1;

	memset(&gd, 0, sizeof(gd));
	gd.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
	gd.Flags = gflags;
	gd.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
	gd.Triangles.VertexCount = vcount;
	gd.Triangles.VertexBuffer.StartAddress = ID3D12Resource_GetGPUVirtualAddress(vb);
	gd.Triangles.VertexBuffer.StrideInBytes = 3 * sizeof(float);

	memset(&inputs, 0, sizeof(inputs));
	inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	inputs.Flags = bflags;
	inputs.NumDescs = 1;
	inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
	inputs.pGeometryDescs = &gd;

	memset(&info, 0, sizeof(info));
	ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(c->dev5, &inputs, &info);
	if (info.ResultDataMaxSizeInBytes == 0 || info.ScratchDataSizeInBytes == 0) {
		printf("  FAIL: BLAS prebuild returned zero size\n");
		goto out;
	}
	as_out->size = RT_ALIGN(info.ResultDataMaxSizeInBytes, 256);
	as_out->scratch_size = RT_ALIGN(info.ScratchDataSizeInBytes, 256);
	as_out->update_scratch_size = RT_ALIGN(info.UpdateScratchDataSizeInBytes, 256);

	if (rt_buf(c, &rt_default_heap, as_out->size, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, &as_out->buf))
		goto out;
	if (rt_buf(c, &rt_default_heap,
		   as_out->scratch_size > as_out->update_scratch_size ? as_out->scratch_size : as_out->update_scratch_size,
		   D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, &as_out->scratch))
		goto out;

	if (rt_alloc_list(c, &alloc, &cl))
		goto out;
	memset(&bd, 0, sizeof(bd));
	bd.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(as_out->buf);
	bd.Inputs = inputs;
	bd.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(as_out->scratch);
	ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &bd, 0, NULL);
	rt_uav_barrier(cl, as_out->buf);
	if (rt_run_list(c, cl, "build_blas_tri"))
		goto out;

	if (vb_out) {
		*vb_out = vb;
		vb = NULL;
	}
	rc = 0;
out:
	RT_RELEASE(cl);
	RT_RELEASE(alloc);
	RT_RELEASE(vb);
	if (rc != 0)
		rt_free_as(as_out);
	return rc;
}

int rt_build_tlas_n(struct rt_ctx *c, const D3D12_RAYTRACING_INSTANCE_DESC *descs, UINT count,
		    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS bflags,
		    ID3D12Resource **inst_out, struct rt_as_buf *as_out)
{
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs;
	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info;
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd;
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	ID3D12Resource *ibuf = NULL;
	int rc = 1;

	memset(as_out, 0, sizeof(*as_out));
	if (!c->dev5)
		return 1;
	if (rt_upload(c, descs, (UINT64)count * sizeof(*descs), &ibuf))
		return 1;

	memset(&inputs, 0, sizeof(inputs));
	inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
	inputs.Flags = bflags;
	inputs.NumDescs = count;
	inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
	inputs.InstanceDescs = ID3D12Resource_GetGPUVirtualAddress(ibuf);

	memset(&info, 0, sizeof(info));
	ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(c->dev5, &inputs, &info);
	if (info.ResultDataMaxSizeInBytes == 0 || info.ScratchDataSizeInBytes == 0) {
		printf("  FAIL: TLAS prebuild returned zero size\n");
		goto out;
	}
	as_out->size = RT_ALIGN(info.ResultDataMaxSizeInBytes, 256);
	as_out->scratch_size = RT_ALIGN(info.ScratchDataSizeInBytes, 256);
	as_out->update_scratch_size = RT_ALIGN(info.UpdateScratchDataSizeInBytes, 256);

	if (rt_buf(c, &rt_default_heap, as_out->size, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, &as_out->buf))
		goto out;
	if (rt_buf(c, &rt_default_heap,
		   as_out->scratch_size > as_out->update_scratch_size ? as_out->scratch_size : as_out->update_scratch_size,
		   D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, &as_out->scratch))
		goto out;

	if (rt_alloc_list(c, &alloc, &cl))
		goto out;
	memset(&bd, 0, sizeof(bd));
	bd.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(as_out->buf);
	bd.Inputs = inputs;
	bd.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(as_out->scratch);
	ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &bd, 0, NULL);
	rt_uav_barrier(cl, as_out->buf);
	if (rt_run_list(c, cl, "build_tlas"))
		goto out;

	if (inst_out) {
		*inst_out = ibuf;
		ibuf = NULL;
	}
	rc = 0;
out:
	RT_RELEASE(cl);
	RT_RELEASE(alloc);
	RT_RELEASE(ibuf);
	if (rc != 0)
		rt_free_as(as_out);
	return rc;
}

int rt_build_tlas_1(struct rt_ctx *c, D3D12_GPU_VIRTUAL_ADDRESS blas_va,
		    UINT inst_id, UINT mask, UINT hit_contrib,
		    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS bflags,
		    ID3D12Resource **inst_out, struct rt_as_buf *as_out)
{
	D3D12_RAYTRACING_INSTANCE_DESC inst;

	memset(&inst, 0, sizeof(inst));
	rt_set_identity_3x4(inst.Transform);
	inst.InstanceID = inst_id;
	inst.InstanceMask = mask;
	inst.InstanceContributionToHitGroupIndex = hit_contrib;
	inst.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_NONE;
	inst.AccelerationStructure = blas_va;
	return rt_build_tlas_n(c, &inst, 1, bflags, inst_out, as_out);
}

int case_caps(struct rt_ctx *c)
{
	char txt_path[MAX_PATH];
	FILE *f;
	D3D12_RAYTRACING_GEOMETRY_DESC g_tri, g_aabb;
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in;
	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info;
	int fail = 0;

	rt_out_path(c, "caps", "txt", txt_path, sizeof(txt_path));
	f = fopen(txt_path, "w");
	if (f)
		rt_print_env(&c->env, f);

	if (!c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0)) {
		printf("  FAIL: DXR not supported (tier=%s, dev5=%p)\n",
		       rt_tier_name(c->env.rt_tier), (void *)c->dev5);
		if (f) {
			fprintf(f, "result=FAIL (no DXR)\n");
			fclose(f);
		}
		return 1;
	}

	memset(&g_tri, 0, sizeof(g_tri));
	g_tri.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
	g_tri.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
	g_tri.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
	g_tri.Triangles.VertexCount = 3;
	g_tri.Triangles.VertexBuffer.StrideInBytes = 12;

	memset(&g_aabb, 0, sizeof(g_aabb));
	g_aabb.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_PROCEDURAL_PRIMITIVE_AABBS;
	g_aabb.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
	g_aabb.AABBs.AABBCount = 2;
	g_aabb.AABBs.AABBs.StrideInBytes = sizeof(D3D12_RAYTRACING_AABB);

	struct {
		const char *label;
		D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE type;
		D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS flags;
		UINT num_descs;
		const D3D12_RAYTRACING_GEOMETRY_DESC *geom;
	} probes[] = {
		{ "blas_tri_default", D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL,
		  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, 1, &g_tri },
		{ "blas_tri_update_compact", D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL,
		  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE |
		  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION, 1, &g_tri },
		{ "blas_tri_fast_trace", D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL,
		  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE, 1, &g_tri },
		{ "blas_aabb_2", D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL,
		  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, 1, &g_aabb },
		{ "tlas_1", D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL,
		  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, 1, NULL },
		{ "tlas_8_update", D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL,
		  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE, 8, NULL },
	};

	for (size_t i = 0; i < ARRAYSIZE(probes); i++) {
		memset(&in, 0, sizeof(in));
		in.Type = probes[i].type;
		in.Flags = probes[i].flags;
		in.NumDescs = probes[i].num_descs;
		in.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
		in.pGeometryDescs = probes[i].geom;
		memset(&info, 0, sizeof(info));
		ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(c->dev5, &in, &info);
		printf("  prebuild %-24s result=%llu scratch=%llu update=%llu\n",
		       probes[i].label, (unsigned long long)info.ResultDataMaxSizeInBytes,
		       (unsigned long long)info.ScratchDataSizeInBytes,
		       (unsigned long long)info.UpdateScratchDataSizeInBytes);
		if (f)
			fprintf(f, "prebuild.%s=%llu,%llu,%llu\n", probes[i].label,
				(unsigned long long)info.ResultDataMaxSizeInBytes,
				(unsigned long long)info.ScratchDataSizeInBytes,
				(unsigned long long)info.UpdateScratchDataSizeInBytes);
		if (info.ResultDataMaxSizeInBytes == 0 || info.ScratchDataSizeInBytes == 0)
			fail = 1;
	}
	if (f) {
		fprintf(f, "result=%s\n", fail ? "FAIL" : "PASS");
		fclose(f);
	}
	return fail;
}

/* Standalone AS build + compacted-size / current-size postbuild readback
 * (no raytracing shader execution). */
int case_as_build(struct rt_ctx *c)
{
	static const float tri[9] = {
		 0.0f,  0.65f, 0.0f,
		 0.65f, -0.55f, 0.0f,
		-0.65f, -0.55f, 0.0f,
	};
	struct rt_as_buf blas = { 0 }, tlas = { 0 };
	ID3D12Resource *vb = NULL, *inst_buf = NULL, *pb_compact = NULL, *pb_cur = NULL;
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	UINT64 compact_sz = 0, cur_sz = 0;
	char txt_path[MAX_PATH];
	FILE *f = NULL;
	int rc = 1;

	if (!c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0))
		return 1;
	if (rt_build_blas_tri(c, tri, 3, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION |
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE,
			      &vb, &blas))
		goto out;
	if (rt_buf(c, &rt_default_heap, 256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &pb_compact))
		goto out;
	if (rt_buf(c, &rt_default_heap, 256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &pb_cur))
		goto out;

	if (rt_alloc_list(c, &alloc, &cl))
		goto out;
	D3D12_GPU_VIRTUAL_ADDRESS blas_va = ID3D12Resource_GetGPUVirtualAddress(blas.buf);
	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC d_comp = {
		ID3D12Resource_GetGPUVirtualAddress(pb_compact),
		D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE
	};
	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC d_cur = {
		ID3D12Resource_GetGPUVirtualAddress(pb_cur),
		D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_CURRENT_SIZE
	};
	ID3D12GraphicsCommandList4_EmitRaytracingAccelerationStructurePostbuildInfo(cl, &d_comp, 1, &blas_va);
	ID3D12GraphicsCommandList4_EmitRaytracingAccelerationStructurePostbuildInfo(cl, &d_cur, 1, &blas_va);
	rt_uav_barrier(cl, pb_compact);
	rt_uav_barrier(cl, pb_cur);
	if (rt_run_list(c, cl, "emit_postbuild"))
		goto out;

	if (rt_readback(c, pb_compact, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, sizeof(compact_sz), &compact_sz))
		goto out;
	if (rt_readback(c, pb_cur, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, sizeof(cur_sz), &cur_sz))
		goto out;

	if (rt_build_tlas_1(c, blas_va, 0, 0xFF, 0,
			    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE,
			    &inst_buf, &tlas))
		goto out;

	printf("  BLAS prebuild=%llu compacted=%llu current=%llu; TLAS prebuild=%llu\n",
	       (unsigned long long)blas.size, (unsigned long long)compact_sz,
	       (unsigned long long)cur_sz, (unsigned long long)tlas.size);

	rt_out_path(c, "as_build", "txt", txt_path, sizeof(txt_path));
	f = fopen(txt_path, "w");
	if (f) {
		rt_print_env(&c->env, f);
		fprintf(f, "blas_prebuild=%llu\nblas_compacted=%llu\nblas_current=%llu\ntlas_prebuild=%llu\n",
			(unsigned long long)blas.size, (unsigned long long)compact_sz,
			(unsigned long long)cur_sz, (unsigned long long)tlas.size);
	}
	if (compact_sz == 0 || compact_sz > blas.size) {
		printf("  FAIL: compacted_size=%llu invalid (prebuild=%llu)\n",
		       (unsigned long long)compact_sz, (unsigned long long)blas.size);
		if (f) { fprintf(f, "result=FAIL\n"); fclose(f); }
		goto out;
	}
	if (f) { fprintf(f, "result=PASS\n"); fclose(f); }
	rc = 0;
out:
	RT_RELEASE(cl);
	RT_RELEASE(alloc);
	RT_RELEASE(pb_cur);
	RT_RELEASE(pb_compact);
	RT_RELEASE(inst_buf);
	RT_RELEASE(vb);
	rt_free_as(&tlas);
	rt_free_as(&blas);
	return rc;
}

static int trace_for_as_check(struct rt_ctx *c, D3D12_GPU_VIRTUAL_ADDRESS tlas_va, UINT w, UINT h, UINT *out)
{
	if (c->env.rt_tier >= D3D12_RAYTRACING_TIER_1_1 || c->force_dxr)
		return rt_run_rq_root(c, tlas_va, w, h, 0xFF, 0, out);
	return rt_run_basic_trace(c, tlas_va, w, h, 0xFF, out);
}

static UINT count_hit_pixels(const UINT *px, UINT n)
{
	UINT hits = 0, i;

	for (i = 0; i < n; i++) {
		UINT r = px[i] & 0xFFu, g = (px[i] >> 8) & 0xFFu;
		/* Miss colors: rayquery ~(26,38,64), rt_basic ~(20,30..76,64..115) */
		if (r > 35 || g > 90)
			hits++;
	}
	return hits;
}

int case_as_update_compact(struct rt_ctx *c)
{
	/* Triangle A on left half, then updated in-place to Triangle B on right half. */
	static const float tri_a[9] = {
		-0.75f,  0.55f, 0.0f,
		-0.10f, -0.55f, 0.0f,
		-0.85f, -0.55f, 0.0f,
	};
	static const float tri_b[9] = {
		 0.45f,  0.60f, 0.0f,
		 0.85f, -0.50f, 0.0f,
		 0.10f, -0.50f, 0.0f,
	};
	UINT w = c->width, h = c->height, npix = w * h;
	UINT *img_a = NULL, *img_b = NULL, *img_c = NULL;
	struct rt_as_buf blas = { 0 }, tlas = { 0 }, tlas_c = { 0 };
	ID3D12Resource *vb_a = NULL, *vb_b = NULL, *inst_buf = NULL, *inst_c = NULL;
	ID3D12Resource *pb_buf = NULL, *blas_compact = NULL;
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	UINT64 compact_sz = 0;
	char path[MAX_PATH];
	int rc = 1;

	if (!c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0)) {
		printf("  FAIL: needs DXR 1.0+ for update/compaction check\n");
		return 1;
	}
	img_a = (UINT *)calloc(npix, sizeof(UINT));
	img_b = (UINT *)calloc(npix, sizeof(UINT));
	img_c = (UINT *)calloc(npix, sizeof(UINT));
	if (!img_a || !img_b || !img_c)
		goto out;

	/* 1. Build BLAS(A) + TLAS(A) and trace img_a */
	if (rt_build_blas_tri(c, tri_a, 3, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE |
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION,
			      &vb_a, &blas))
		goto out;
	if (rt_build_tlas_1(c, ID3D12Resource_GetGPUVirtualAddress(blas.buf), 0, 0xFF, 0,
			    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE,
			    &inst_buf, &tlas))
		goto out;
	if (trace_for_as_check(c, ID3D12Resource_GetGPUVirtualAddress(tlas.buf), w, h, img_a))
		goto out;

	/* 2. Update BLAS in-place to tri_b, update TLAS in-place, emit compacted size */
	if (rt_upload(c, tri_b, sizeof(tri_b), &vb_b))
		goto out;
	if (rt_buf(c, &rt_default_heap, 256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &pb_buf))
		goto out;
	if (rt_alloc_list(c, &alloc, &cl))
		goto out;

	D3D12_RAYTRACING_GEOMETRY_DESC gd;
	memset(&gd, 0, sizeof(gd));
	gd.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
	gd.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
	gd.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
	gd.Triangles.VertexCount = 3;
	gd.Triangles.VertexBuffer.StartAddress = ID3D12Resource_GetGPUVirtualAddress(vb_b);
	gd.Triangles.VertexBuffer.StrideInBytes = 12;

	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC ublas;
	memset(&ublas, 0, sizeof(ublas));
	ublas.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(blas.buf);
	ublas.SourceAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(blas.buf);
	ublas.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(blas.scratch);
	ublas.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	ublas.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE |
			     D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION |
			     D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
	ublas.Inputs.NumDescs = 1;
	ublas.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
	ublas.Inputs.pGeometryDescs = &gd;

	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC pbd = {
		ID3D12Resource_GetGPUVirtualAddress(pb_buf),
		D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE
	};
	ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &ublas, 1, &pbd);
	rt_uav_barrier(cl, blas.buf);

	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC utlas;
	memset(&utlas, 0, sizeof(utlas));
	utlas.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(tlas.buf);
	utlas.SourceAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(tlas.buf);
	utlas.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(tlas.scratch);
	utlas.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
	utlas.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE |
			     D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
	utlas.Inputs.NumDescs = 1;
	utlas.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
	utlas.Inputs.InstanceDescs = ID3D12Resource_GetGPUVirtualAddress(inst_buf);
	ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &utlas, 0, NULL);
	rt_uav_barrier(cl, tlas.buf);
	if (rt_run_list(c, cl, "update_blas_tlas"))
		goto out;
	RT_RELEASE(cl);
	RT_RELEASE(alloc);

	if (rt_readback(c, pb_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, sizeof(compact_sz), &compact_sz))
		goto out;
	if (trace_for_as_check(c, ID3D12Resource_GetGPUVirtualAddress(tlas.buf), w, h, img_b))
		goto out;

	/* 3. Compact BLAS into a tightly-sized buffer, rebuild TLAS, trace img_c */
	if (compact_sz == 0 || compact_sz > blas.size) {
		printf("  FAIL: bad compacted size %llu\n", (unsigned long long)compact_sz);
		goto out;
	}
	if (rt_buf(c, &rt_default_heap, RT_ALIGN(compact_sz, 256), D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, &blas_compact))
		goto out;
	if (rt_alloc_list(c, &alloc, &cl))
		goto out;
	ID3D12GraphicsCommandList4_CopyRaytracingAccelerationStructure(
		cl, ID3D12Resource_GetGPUVirtualAddress(blas_compact),
		ID3D12Resource_GetGPUVirtualAddress(blas.buf),
		D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT);
	rt_uav_barrier(cl, blas_compact);
	if (rt_run_list(c, cl, "compact_blas"))
		goto out;
	if (rt_build_tlas_1(c, ID3D12Resource_GetGPUVirtualAddress(blas_compact), 0, 0xFF, 0,
			    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &inst_c, &tlas_c))
		goto out;
	if (trace_for_as_check(c, ID3D12Resource_GetGPUVirtualAddress(tlas_c.buf), w, h, img_c))
		goto out;

	UINT hits_a = count_hit_pixels(img_a, npix);
	UINT hits_b = count_hit_pixels(img_b, npix);
	UINT hits_c = count_hit_pixels(img_c, npix);
	UINT diff_ab = 0, diff_bc = 0;
	for (UINT i = 0; i < npix; i++) {
		if (img_a[i] != img_b[i]) diff_ab++;
		if (img_b[i] != img_c[i]) diff_bc++;
	}

	rt_out_path(c, "as_update_compact", "ppm", path, sizeof(path));
	rt_write_ppm(path, w, h, img_c);
	rt_out_path(c, "as_update_compact", "txt", path, sizeof(path));
	FILE *f = fopen(path, "w");
	if (f) {
		rt_print_env(&c->env, f);
		fprintf(f, "blas_prebuild=%llu\nblas_compacted=%llu\nhits_a=%u\nhits_b=%u\nhits_c=%u\ndiff_ab=%u\ndiff_bc=%u\n",
			(unsigned long long)blas.size, (unsigned long long)compact_sz,
			hits_a, hits_b, hits_c, diff_ab, diff_bc);
		fclose(f);
	}
	printf("  hits: A=%u B=%u compact=%u; diff(A,B)=%u diff(B,compact)=%u; size %llu -> %llu\n",
	       hits_a, hits_b, hits_c, diff_ab, diff_bc,
	       (unsigned long long)blas.size, (unsigned long long)compact_sz);

	if (hits_a < 100 || hits_b < 100 || diff_ab < 200 || diff_bc != 0) {
		printf("  FAIL: update or compaction mismatch\n");
		goto out;
	}
	rc = 0;
out:
	RT_RELEASE(cl);
	RT_RELEASE(alloc);
	RT_RELEASE(blas_compact);
	RT_RELEASE(pb_buf);
	RT_RELEASE(inst_c);
	RT_RELEASE(inst_buf);
	RT_RELEASE(vb_b);
	RT_RELEASE(vb_a);
	rt_free_as(&tlas_c);
	rt_free_as(&tlas);
	rt_free_as(&blas);
	free(img_c);
	free(img_b);
	free(img_a);
	return rc;
}

/* Test all 13 DXR triangle vertex formats (6 DXR 1.0 + 7 DXR 1.1) plus
 * 16-bit and 32-bit indexed geometry and BLAS Transform3x4. */
int case_rt_vformats(struct rt_ctx *c)
{
	struct vf_spec {
		const char *name;
		DXGI_FORMAT fmt;
		DXGI_FORMAT idx_fmt;
		bool use_xform;
		bool tier11_only;
		UINT max_mismatch;
	};
	static const struct vf_spec specs[] = {
		{ "R32G32B32_FLOAT",       DXGI_FORMAT_R32G32B32_FLOAT,       DXGI_FORMAT_UNKNOWN,  false, false, 0  },
		{ "R32G32_FLOAT",          DXGI_FORMAT_R32G32_FLOAT,          DXGI_FORMAT_UNKNOWN,  false, false, 8  },
		{ "R16G16B16A16_FLOAT",    DXGI_FORMAT_R16G16B16A16_FLOAT,    DXGI_FORMAT_UNKNOWN,  false, false, 16 },
		{ "R16G16_FLOAT",          DXGI_FORMAT_R16G16_FLOAT,          DXGI_FORMAT_UNKNOWN,  false, false, 16 },
		{ "R16G16B16A16_SNORM",    DXGI_FORMAT_R16G16B16A16_SNORM,    DXGI_FORMAT_UNKNOWN,  false, false, 16 },
		{ "R16G16_SNORM",          DXGI_FORMAT_R16G16_SNORM,          DXGI_FORMAT_UNKNOWN,  false, false, 16 },
		{ "R16G16B16A16_UNORM",    DXGI_FORMAT_R16G16B16A16_UNORM,    DXGI_FORMAT_UNKNOWN,  false, true,  16 },
		{ "R16G16_UNORM",          DXGI_FORMAT_R16G16_UNORM,          DXGI_FORMAT_UNKNOWN,  false, true,  16 },
		{ "R10G10B10A2_UNORM",     DXGI_FORMAT_R10G10B10A2_UNORM,     DXGI_FORMAT_UNKNOWN,  false, true,  24 },
		{ "R8G8B8A8_UNORM",        DXGI_FORMAT_R8G8B8A8_UNORM,        DXGI_FORMAT_UNKNOWN,  false, true,  40 },
		{ "R8G8_UNORM",            DXGI_FORMAT_R8G8_UNORM,            DXGI_FORMAT_UNKNOWN,  false, true,  40 },
		{ "R8G8B8A8_SNORM",        DXGI_FORMAT_R8G8B8A8_SNORM,        DXGI_FORMAT_UNKNOWN,  false, true,  48 },
		{ "R8G8_SNORM",            DXGI_FORMAT_R8G8_SNORM,            DXGI_FORMAT_UNKNOWN,  false, true,  48 },
		{ "R32G32B32_IDX16",       DXGI_FORMAT_R32G32B32_FLOAT,       DXGI_FORMAT_R16_UINT, false, false, 8  },
		{ "R32G32B32_IDX32_XFORM", DXGI_FORMAT_R32G32B32_FLOAT,       DXGI_FORMAT_R32_UINT, true,  false, 8  },
	};
	/* Triangle in [0.15, 0.85] so both UNORM and SNORM represent it cleanly;
	 * TLAS instance transform centers and scales it into [-0.7, +0.7]. */
	static const float tri[3][3] = {
		{ 0.50f, 0.82f, 0.0f },
		{ 0.85f, 0.18f, 0.0f },
		{ 0.15f, 0.18f, 0.0f },
	};
	UINT tw = 32, th = 32;
	UINT cols = 5, rows = 3;
	UINT grid_w = tw * cols, grid_h = th * rows;
	UINT *composite = (UINT *)calloc(grid_w * grid_h, sizeof(UINT));
	UINT *tile = (UINT *)calloc(tw * th, sizeof(UINT));
	UINT *ref_tile = (UINT *)calloc(tw * th, sizeof(UINT));
	char path[MAX_PATH];
	FILE *f = NULL;
	int failed = 0;

	if (!composite || !tile || !ref_tile || !c->dev5) {
		free(composite); free(tile); free(ref_tile);
		return 1;
	}
	rt_out_path(c, "rt_vformats", "txt", path, sizeof(path));
	f = fopen(path, "w");
	if (f)
		rt_print_env(&c->env, f);

	for (size_t s = 0; s < ARRAYSIZE(specs); s++) {
		unsigned char vdata[64];
		UINT stride = 0;
		bool required = !specs[s].tier11_only || (c->env.rt_tier >= D3D12_RAYTRACING_TIER_1_1);
		memset(vdata, 0, sizeof(vdata));

		for (int v = 0; v < 3; v++) {
			float x = tri[v][0], y = tri[v][1], z = tri[v][2];
			if (specs[s].use_xform)
				x -= 0.20f;
			switch (specs[s].fmt) {
			case DXGI_FORMAT_R32G32B32_FLOAT: {
				float *p = (float *)(vdata + v * 12);
				p[0] = x; p[1] = y; p[2] = z; stride = 12; break;
			}
			case DXGI_FORMAT_R32G32_FLOAT: {
				float *p = (float *)(vdata + v * 8);
				p[0] = x; p[1] = y; stride = 8; break;
			}
			case DXGI_FORMAT_R16G16B16A16_FLOAT: {
				uint16_t *p = (uint16_t *)(vdata + v * 8);
				p[0] = rt_f32_to_f16(x); p[1] = rt_f32_to_f16(y);
				p[2] = rt_f32_to_f16(z); p[3] = rt_f32_to_f16(1.0f); stride = 8; break;
			}
			case DXGI_FORMAT_R16G16_FLOAT: {
				uint16_t *p = (uint16_t *)(vdata + v * 4);
				p[0] = rt_f32_to_f16(x); p[1] = rt_f32_to_f16(y); stride = 4; break;
			}
			case DXGI_FORMAT_R16G16B16A16_SNORM: {
				int16_t *p = (int16_t *)(vdata + v * 8);
				p[0] = (int16_t)lrintf(x * 32767.0f); p[1] = (int16_t)lrintf(y * 32767.0f);
				p[2] = (int16_t)lrintf(z * 32767.0f); p[3] = 32767; stride = 8; break;
			}
			case DXGI_FORMAT_R16G16_SNORM: {
				int16_t *p = (int16_t *)(vdata + v * 4);
				p[0] = (int16_t)lrintf(x * 32767.0f); p[1] = (int16_t)lrintf(y * 32767.0f); stride = 4; break;
			}
			case DXGI_FORMAT_R16G16B16A16_UNORM: {
				uint16_t *p = (uint16_t *)(vdata + v * 8);
				p[0] = (uint16_t)lrintf(x * 65535.0f); p[1] = (uint16_t)lrintf(y * 65535.0f);
				p[2] = (uint16_t)lrintf(z * 65535.0f); p[3] = 65535u; stride = 8; break;
			}
			case DXGI_FORMAT_R16G16_UNORM: {
				uint16_t *p = (uint16_t *)(vdata + v * 4);
				p[0] = (uint16_t)lrintf(x * 65535.0f); p[1] = (uint16_t)lrintf(y * 65535.0f); stride = 4; break;
			}
			case DXGI_FORMAT_R10G10B10A2_UNORM: {
				uint32_t rx = (uint32_t)lrintf(x * 1023.0f) & 0x3FFu;
				uint32_t ry = (uint32_t)lrintf(y * 1023.0f) & 0x3FFu;
				uint32_t rz = (uint32_t)lrintf(z * 1023.0f) & 0x3FFu;
				uint32_t *p = (uint32_t *)(vdata + v * 4);
				*p = rx | (ry << 10) | (rz << 20) | (3u << 30); stride = 4; break;
			}
			case DXGI_FORMAT_R8G8B8A8_UNORM: {
				uint8_t *p = (uint8_t *)(vdata + v * 4);
				p[0] = (uint8_t)lrintf(x * 255.0f); p[1] = (uint8_t)lrintf(y * 255.0f);
				p[2] = (uint8_t)lrintf(z * 255.0f); p[3] = 255u; stride = 4; break;
			}
			case DXGI_FORMAT_R8G8_UNORM: {
				uint8_t *p = (uint8_t *)(vdata + v * 2);
				p[0] = (uint8_t)lrintf(x * 255.0f); p[1] = (uint8_t)lrintf(y * 255.0f); stride = 2; break;
			}
			case DXGI_FORMAT_R8G8B8A8_SNORM: {
				int8_t *p = (int8_t *)(vdata + v * 4);
				p[0] = (int8_t)lrintf(x * 127.0f); p[1] = (int8_t)lrintf(y * 127.0f);
				p[2] = (int8_t)lrintf(z * 127.0f); p[3] = 127; stride = 4; break;
			}
			case DXGI_FORMAT_R8G8_SNORM: {
				int8_t *p = (int8_t *)(vdata + v * 2);
				p[0] = (int8_t)lrintf(x * 127.0f); p[1] = (int8_t)lrintf(y * 127.0f); stride = 2; break;
			}
			default:
				break;
			}
		}

		ID3D12Resource *vb = NULL, *ib = NULL, *xf = NULL, *inst_buf = NULL;
		struct rt_as_buf blas = { 0 }, tlas = { 0 };
		ID3D12CommandAllocator *alloc = NULL;
		ID3D12GraphicsCommandList4 *cl = NULL;
		int ok = 0;

		if (rt_upload(c, vdata, stride * 3, &vb))
			goto next_fmt;
		if (specs[s].idx_fmt == DXGI_FORMAT_R16_UINT) {
			uint16_t idx16[3] = { 0, 1, 2 };
			if (rt_upload(c, idx16, sizeof(idx16), &ib))
				goto next_fmt;
		} else if (specs[s].idx_fmt == DXGI_FORMAT_R32_UINT) {
			uint32_t idx32[3] = { 0, 1, 2 };
			if (rt_upload(c, idx32, sizeof(idx32), &ib))
				goto next_fmt;
		}
		if (specs[s].use_xform) {
			float m[3][4];
			rt_set_identity_3x4(m);
			m[0][3] = 0.20f;
			if (rt_upload(c, m, sizeof(m), &xf))
				goto next_fmt;
		}

		D3D12_RAYTRACING_GEOMETRY_DESC gd;
		memset(&gd, 0, sizeof(gd));
		gd.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
		gd.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
		gd.Triangles.Transform3x4 = xf ? ID3D12Resource_GetGPUVirtualAddress(xf) : 0;
		gd.Triangles.IndexFormat = specs[s].idx_fmt;
		gd.Triangles.VertexFormat = specs[s].fmt;
		gd.Triangles.IndexCount = ib ? 3 : 0;
		gd.Triangles.VertexCount = 3;
		gd.Triangles.IndexBuffer = ib ? ID3D12Resource_GetGPUVirtualAddress(ib) : 0;
		gd.Triangles.VertexBuffer.StartAddress = ID3D12Resource_GetGPUVirtualAddress(vb);
		gd.Triangles.VertexBuffer.StrideInBytes = stride;

		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in;
		D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info;
		memset(&in, 0, sizeof(in));
		in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
		in.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE;
		in.NumDescs = 1;
		in.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
		in.pGeometryDescs = &gd;
		memset(&info, 0, sizeof(info));
		ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(c->dev5, &in, &info);
		if (!info.ResultDataMaxSizeInBytes || !info.ScratchDataSizeInBytes)
			goto next_fmt;

		blas.size = RT_ALIGN(info.ResultDataMaxSizeInBytes, 256);
		blas.scratch_size = RT_ALIGN(info.ScratchDataSizeInBytes, 256);
		if (rt_buf(c, &rt_default_heap, blas.size, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
			   D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, &blas.buf) ||
		    rt_buf(c, &rt_default_heap, blas.scratch_size, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
			   D3D12_RESOURCE_STATE_COMMON, &blas.scratch) ||
		    rt_alloc_list(c, &alloc, &cl))
			goto next_fmt;

		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd;
		memset(&bd, 0, sizeof(bd));
		bd.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(blas.buf);
		bd.Inputs = in;
		bd.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(blas.scratch);
		ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &bd, 0, NULL);
		rt_uav_barrier(cl, blas.buf);
		if (rt_run_list(c, cl, specs[s].name))
			goto next_fmt;

		/* Center [0.15, 0.85] -> [-0.63, +0.63] via TLAS transform. */
		D3D12_RAYTRACING_INSTANCE_DESC inst;
		memset(&inst, 0, sizeof(inst));
		rt_set_identity_3x4(inst.Transform);
		inst.Transform[0][0] = 1.8f; inst.Transform[0][3] = -0.90f;
		inst.Transform[1][1] = 1.8f; inst.Transform[1][3] = -0.88f;
		inst.InstanceMask = 0xFF;
		inst.AccelerationStructure = ID3D12Resource_GetGPUVirtualAddress(blas.buf);
		if (rt_build_tlas_n(c, &inst, 1, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &inst_buf, &tlas))
			goto next_fmt;
		if (rt_run_basic_trace(c, ID3D12Resource_GetGPUVirtualAddress(tlas.buf), tw, th, 0xFF, tile))
			goto next_fmt;

		UINT gx = (UINT)(s % cols) * tw, gy = (UINT)(s / cols) * th;
		for (UINT y = 0; y < th; y++)
			memcpy(composite + (gy + y) * grid_w + gx, tile + y * tw, tw * sizeof(UINT));

		if (s == 0) {
			memcpy(ref_tile, tile, tw * th * sizeof(UINT));
			UINT cp = tile[(th / 2) * tw + (tw / 2)];
			ok = ((cp & 0xFFu) > 40 || ((cp >> 8) & 0xFFu) > 60);
			printf("  vformat %-22s ref_ok=%d\n", specs[s].name, ok);
			if (f)
				fprintf(f, "%s=ref_ok:%d\n", specs[s].name, ok);
		} else {
			UINT mismatch = 0;
			int max_d = 0;
			for (UINT i = 0; i < tw * th; i++) {
				int dr = abs((int)(tile[i] & 0xFFu) - (int)(ref_tile[i] & 0xFFu));
				int dg = abs((int)((tile[i] >> 8) & 0xFFu) - (int)((ref_tile[i] >> 8) & 0xFFu));
				int db = abs((int)((tile[i] >> 16) & 0xFFu) - (int)((ref_tile[i] >> 16) & 0xFFu));
				int dm = dr > dg ? (dr > db ? dr : db) : (dg > db ? dg : db);
				if (dm > max_d) max_d = dm;
				if (dm > 6) mismatch++;
			}
			ok = (mismatch <= specs[s].max_mismatch);
			printf("  vformat %-22s mismatch=%u/%u max_diff=%d -> %s\n",
			       specs[s].name, mismatch, tw * th, max_d, ok ? "PASS" : "FAIL");
			if (f)
				fprintf(f, "%s=mismatch:%u,max_diff:%d,%s\n",
					specs[s].name, mismatch, max_d, ok ? "PASS" : "FAIL");
		}
next_fmt:
		if (!ok && required)
			failed++;
		RT_RELEASE(cl);
		RT_RELEASE(alloc);
		RT_RELEASE(inst_buf);
		RT_RELEASE(xf);
		RT_RELEASE(ib);
		RT_RELEASE(vb);
		rt_free_as(&tlas);
		rt_free_as(&blas);
	}

	rt_out_path(c, "rt_vformats", "ppm", path, sizeof(path));
	rt_write_ppm(path, grid_w, grid_h, composite);
	if (f) {
		fprintf(f, "failed=%d\nresult=%s\n", failed, failed ? "FAIL" : "PASS");
		fclose(f);
	}
	free(ref_tile);
	free(tile);
	free(composite);
	return failed ? 1 : 0;
}
