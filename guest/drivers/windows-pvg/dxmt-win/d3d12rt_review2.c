// SPDX-License-Identifier: MIT
//
// Review-driven DXR correctness cases (part 2):
//   4. rt_as_barrier:  100k+ tri build -> postbuild compacted size -> clone -> compact in ONE CL
//                      across 16 changing rounds, plus cloning a compacted BLAS out of a larger
//                      pool into an exact-compacted-size buffer
//   5. rt_blas_pool:   2500 shifting-offset build/compact cycles in a 16 MiB pool + placed-buffer
//                      VA overlap release check
//   6. rt_alias_mtq:   two DispatchRays separated ONLY by an aliasing barrier, plus concurrent
//                      DIRECT + COMPUTE queue submissions while replacing an AS with changing size

#include "d3d12rt.h"
#include "rt/rt_shaders.h"
#include <psapi.h>

static void query_proc_mem(double *priv_mb, DWORD *handles)
{
	PROCESS_MEMORY_COUNTERS_EX pmc;
	memset(&pmc, 0, sizeof(pmc));
	pmc.cb = sizeof(pmc);
	*priv_mb = 0.0;
	*handles = 0;
	if (GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pmc, sizeof(pmc)))
		*priv_mb = (double)pmc.PrivateUsage / (1024.0 * 1024.0);
	GetProcessHandleCount(GetCurrentProcess(), handles);
}

/* =========================================================================
 * 4. rt_as_barrier: 100k+ tris, same-CL build->size->clone->compact + tight clone
 * ========================================================================= */
int case_rt_as_barrier(struct rt_ctx *c)
{
	const UINT w = 64, h = 64, rounds = 16;
	struct rt_bench_mesh mesh = { 0 };
	ID3D12Resource *vb_up = NULL, *vb_def = NULL, *ib_def = NULL, *dummy_src = NULL, *dummy_dst = NULL;
	ID3D12Resource *raw_blas = NULL, *raw_scr = NULL, *clone_blas = NULL, *pool_buf = NULL;
	ID3D12Resource *post_buf = NULL, *post_rb = NULL, *tight_clone = NULL, *inst_buf = NULL;
	struct rt_as_buf tlas = { 0 };
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	UINT *px_ref = (UINT *)calloc((size_t)w * h, sizeof(UINT));
	UINT *px_clone = (UINT *)calloc((size_t)w * h, sizeof(UINT));
	UINT *px_tight = (UINT *)calloc((size_t)w * h, sizeof(UINT));
	UINT *px_comb = (UINT *)calloc((size_t)(w * 2u) * h, sizeof(UINT));
	int rc = 1;

	if (!px_ref || !px_clone || !px_tight || !px_comb || !c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0)) {
		printf("  FAIL: DXR 1.0 required\n");
		goto out;
	}
	if (rt_bench_build_static(102400u, &mesh))
		goto out;
	UINT tri_count = mesh.icount / 3u;
	UINT64 vb_bytes = (UINT64)mesh.vcount * 3u * sizeof(float);
	UINT64 ib_bytes = (UINT64)mesh.icount * sizeof(UINT);

	if (rt_upload(c, mesh.verts, vb_bytes, &vb_up) ||
	    rt_bench_upload_default(c, mesh.verts, vb_bytes, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &vb_def) ||
	    rt_bench_upload_default(c, mesh.indices, ib_bytes, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &ib_def) ||
	    rt_buf(c, &rt_upload_heap, 256, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &dummy_src) ||
	    rt_buf(c, &rt_default_heap, 256, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &dummy_dst) ||
	    rt_buf(c, &rt_default_heap, 256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &post_buf) ||
	    rt_buf(c, &rt_readback_heap, 256, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &post_rb) ||
	    rt_alloc_list(c, &alloc, &cl))
		goto out;
	ID3D12GraphicsCommandList4_Close(cl);

	D3D12_RAYTRACING_GEOMETRY_DESC g;
	rt_bench_set_tri_geom(&g, vb_def, mesh.vcount, ib_def, mesh.icount);
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in_b = { 0 };
	in_b.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	in_b.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION |
		     D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
	in_b.NumDescs = 1; in_b.pGeometryDescs = &g;
	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO pi = { 0 };
	ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(c->dev5, &in_b, &pi);
	UINT64 raw_sz = RT_ALIGN(pi.ResultDataMaxSizeInBytes, 256);
	UINT64 scr_sz = RT_ALIGN(pi.ScratchDataSizeInBytes, 256);

	/* pool_buf is 2 * raw_sz so compacted BLAS lives inside a larger pool (tests fault #6) */
	if (rt_buf(c, &rt_default_heap, raw_sz, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, &raw_blas) ||
	    rt_buf(c, &rt_default_heap, scr_sz, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_COMMON, &raw_scr) ||
	    rt_buf(c, &rt_default_heap, raw_sz, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, &clone_blas) ||
	    rt_buf(c, &rt_default_heap, raw_sz * 2u, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, &pool_buf))
		goto out;

	/* Build synchronized reference first (separate CL + fence wait) */
	ID3D12CommandAllocator_Reset(alloc);
	ID3D12GraphicsCommandList4_Reset(cl, alloc, NULL);
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd = { 0 };
	bd.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(raw_blas);
	bd.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(raw_scr);
	bd.Inputs = in_b;
	ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &bd, 0, NULL);
	rt_uav_barrier(cl, raw_blas);
	if (rt_run_list(c, cl, "rt_as_barrier_ref_build"))
		goto out;

	/* Scale/translate mesh into [-0.9, 0.9] view box for rt_run_basic_trace */
	D3D12_RAYTRACING_INSTANCE_DESC inst;
	memset(&inst, 0, sizeof(inst));
	rt_set_identity_3x4(inst.Transform);
	inst.Transform[0][0] = 0.28f; inst.Transform[1][1] = 0.28f; inst.Transform[2][2] = 0.28f;
	inst.Transform[1][3] = -0.25f; inst.Transform[2][3] = 0.5f;
	inst.InstanceMask = 0xFF;
	inst.AccelerationStructure = ID3D12Resource_GetGPUVirtualAddress(raw_blas);
	if (rt_build_tlas_n(c, &inst, 1, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &inst_buf, &tlas) ||
	    rt_run_basic_trace(c, ID3D12Resource_GetGPUVirtualAddress(tlas.buf), w, h, 0xFF, px_ref))
		goto out;

	/* 16 rounds: mutate vertices -> ONE CL with copy + build + postbuild size + clone + compact */
	UINT64 last_comp = 0, min_comp = UINT64_MAX, max_comp = 0;
	UINT bad_sizes = 0;
	for (UINT r = 0; r < rounds; r++) {
		float shift = (r + 1 == rounds) ? 0.0f : 0.15f * sinf((float)r * 0.7f);
		float *vp = NULL;
		if (SUCCEEDED(ID3D12Resource_Map(vb_up, 0, NULL, (void **)&vp))) {
			for (UINT v = 0; v < mesh.vcount; v++) {
				vp[v * 3 + 0] = mesh.verts[v * 3 + 0] + shift;
				vp[v * 3 + 1] = mesh.verts[v * 3 + 1];
				vp[v * 3 + 2] = mesh.verts[v * 3 + 2];
			}
			ID3D12Resource_Unmap(vb_up, 0, NULL);
		}
		ID3D12CommandAllocator_Reset(alloc);
		ID3D12GraphicsCommandList4_Reset(cl, alloc, NULL);
		/* Upload updated VB + dummy copy so encoder has sub_ops > 0 before DXR commands */
		rt_transition(cl, vb_def, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
		ID3D12GraphicsCommandList4_CopyBufferRegion(cl, vb_def, 0, vb_up, 0, vb_bytes);
		ID3D12GraphicsCommandList4_CopyBufferRegion(cl, dummy_dst, 0, dummy_src, 0, 256);
		rt_transition(cl, vb_def, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

		/* Build -> UAV -> EmitPostbuild(COMPACTED_SIZE) -> UAV -> CLONE -> UAV -> COMPACT into pool */
		ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &bd, 0, NULL);
		rt_uav_barrier(cl, raw_blas);

		D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC pbi = {
			ID3D12Resource_GetGPUVirtualAddress(post_buf),
			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE
		};
		D3D12_GPU_VIRTUAL_ADDRESS src_va = ID3D12Resource_GetGPUVirtualAddress(raw_blas);
		ID3D12GraphicsCommandList4_EmitRaytracingAccelerationStructurePostbuildInfo(cl, &pbi, 1, &src_va);
		rt_uav_barrier(cl, raw_blas);

		ID3D12GraphicsCommandList4_CopyRaytracingAccelerationStructure(
			cl, ID3D12Resource_GetGPUVirtualAddress(clone_blas), src_va,
			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_CLONE);
		rt_uav_barrier(cl, clone_blas);

		ID3D12GraphicsCommandList4_CopyRaytracingAccelerationStructure(
			cl, ID3D12Resource_GetGPUVirtualAddress(pool_buf), src_va,
			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT);
		rt_uav_barrier(cl, pool_buf);

		rt_transition(cl, post_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
		ID3D12GraphicsCommandList4_CopyBufferRegion(cl, post_rb, 0, post_buf, 0, 16);
		rt_transition(cl, post_buf, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

		if (rt_run_list(c, cl, "rt_as_barrier_round"))
			goto out;
		UINT64 *rb = NULL;
		ID3D12Resource_Map(post_rb, 0, NULL, (void **)&rb);
		last_comp = rb[0];
		ID3D12Resource_Unmap(post_rb, 0, NULL);
		if (last_comp == 0 || last_comp > raw_sz) bad_sizes++;
		if (last_comp < min_comp) min_comp = last_comp;
		if (last_comp > max_comp) max_comp = last_comp;
	}

	/* Verify final same-CL clone matches synchronized reference */
	inst.AccelerationStructure = ID3D12Resource_GetGPUVirtualAddress(clone_blas);
	RT_RELEASE(inst_buf); rt_free_as(&tlas);
	if (rt_build_tlas_n(c, &inst, 1, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &inst_buf, &tlas) ||
	    rt_run_basic_trace(c, ID3D12Resource_GetGPUVirtualAddress(tlas.buf), w, h, 0xFF, px_clone))
		goto out;

	/* Fault #6 check: clone compacted BLAS from 2*raw_sz pool into buffer of EXACT compacted size */
	UINT64 tight_sz = RT_ALIGN(last_comp ? last_comp : raw_sz, 256);
	bool tight_ok = false;
	HRESULT dev_rem = S_OK;
	if (rt_buf(c, &rt_default_heap, tight_sz, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, &tight_clone) == 0) {
		ID3D12CommandAllocator_Reset(alloc);
		ID3D12GraphicsCommandList4_Reset(cl, alloc, NULL);
		ID3D12GraphicsCommandList4_CopyRaytracingAccelerationStructure(
			cl, ID3D12Resource_GetGPUVirtualAddress(tight_clone),
			ID3D12Resource_GetGPUVirtualAddress(pool_buf),
			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_CLONE);
		rt_uav_barrier(cl, tight_clone);
		if (rt_run_list(c, cl, "rt_as_barrier_tight_clone") == 0) {
			inst.AccelerationStructure = ID3D12Resource_GetGPUVirtualAddress(tight_clone);
			RT_RELEASE(inst_buf); rt_free_as(&tlas);
			if (rt_build_tlas_n(c, &inst, 1, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE,
					    &inst_buf, &tlas) == 0 &&
			    rt_run_basic_trace(c, ID3D12Resource_GetGPUVirtualAddress(tlas.buf), w, h, 0xFF, px_tight) == 0) {
				tight_ok = true;
			}
		}
		dev_rem = ID3D12Device_GetDeviceRemovedReason(c->dev);
	}

	UINT diff_clone = 0, diff_tight = 0;
	for (UINT i = 0; i < w * h; i++) {
		if (px_clone[i] != px_ref[i]) diff_clone++;
		if (px_tight[i] != px_ref[i]) diff_tight++;
	}
	for (UINT y = 0; y < h; y++) {
		memcpy(px_comb + (size_t)y * (w * 2u), px_clone + (size_t)y * w, (size_t)w * 4);
		memcpy(px_comb + (size_t)y * (w * 2u) + w, px_tight + (size_t)y * w, (size_t)w * 4);
	}
	bool ok = (bad_sizes == 0 && diff_clone == 0 && tight_ok && diff_tight == 0 && dev_rem == S_OK);
	char sum[224];
	snprintf(sum, sizeof(sum),
		 "tris=%u rounds=%u raw_kb=%llu comp_kb=%llu..%llu bad_sz=%u diff_clone=%u tight_ok=%d diff_tight=%u dev_rem=0x%08lx result=%s",
		 tri_count, rounds, (unsigned long long)(raw_sz >> 10),
		 (unsigned long long)(min_comp >> 10), (unsigned long long)(max_comp >> 10),
		 bad_sizes, diff_clone, tight_ok ? 1 : 0, diff_tight, (unsigned long)dev_rem,
		 ok ? "PASS" : "FAIL");
	rt_eng_save_out(c, "rt_as_barrier", w * 2u, h, px_comb, sum);
	printf("  rt_as_barrier: %s\n", sum);
	rc = ok ? 0 : 1;
out:
	RT_RELEASE(cl); RT_RELEASE(alloc);
	RT_RELEASE(inst_buf); rt_free_as(&tlas);
	RT_RELEASE(tight_clone); RT_RELEASE(post_rb); RT_RELEASE(post_buf);
	RT_RELEASE(pool_buf); RT_RELEASE(clone_blas); RT_RELEASE(raw_scr); RT_RELEASE(raw_blas);
	RT_RELEASE(dummy_dst); RT_RELEASE(dummy_src);
	RT_RELEASE(ib_def); RT_RELEASE(vb_def); RT_RELEASE(vb_up);
	rt_bench_mesh_free(&mesh);
	free(px_comb); free(px_tight); free(px_clone); free(px_ref);
	return rc;
}

/* =========================================================================
 * 5. rt_blas_pool: 2500 shifting-offset pool cycles + placed-buffer overlap
 * ========================================================================= */
int case_rt_blas_pool(struct rt_ctx *c)
{
	const UINT w = 64, h = 64, total_cycles = 2500, batch = 25, live_n = 16;
	const UINT grid_n = 4, vcount = grid_n * grid_n * 6u; /* 32 tris -> multi-KiB BLAS */
	const UINT64 vb_stride = 2048u;
	const UINT64 pool_bytes = 16u * 1024u * 1024u;
	ID3D12Resource *vb_pool = NULL, *raw_buf = NULL, *scr_buf = NULL, *pool_buf = NULL, *inst_buf = NULL;
	ID3D12Heap *ov_heap = NULL;
	ID3D12Resource *ov_a = NULL, *ov_b = NULL, *ov_vb = NULL, *ov_scr = NULL, *ov_inst = NULL;
	struct rt_as_buf tlas = { 0 }, ov_tlas = { 0 };
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	UINT *px = (UINT *)calloc((size_t)w * h, sizeof(UINT));
	UINT *px_ov = (UINT *)calloc((size_t)w * h, sizeof(UINT));
	int rc = 1;

	if (!px || !px_ov || !c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0)) {
		printf("  FAIL: DXR 1.0 required\n");
		goto out;
	}
	double priv0 = 0.0, priv1 = 0.0;
	DWORD hnd0 = 0, hnd1 = 0;
	query_proc_mem(&priv0, &hnd0);

	if (rt_buf(c, &rt_upload_heap, (UINT64)batch * vb_stride, D3D12_RESOURCE_FLAG_NONE,
		   D3D12_RESOURCE_STATE_GENERIC_READ, &vb_pool) ||
	    rt_buf(c, &rt_default_heap, pool_bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, &pool_buf) ||
	    rt_alloc_list(c, &alloc, &cl))
		goto out;
	ID3D12GraphicsCommandList4_Close(cl);

	D3D12_RAYTRACING_GEOMETRY_DESC g;
	memset(&g, 0, sizeof(g));
	g.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
	g.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
	g.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
	g.Triangles.VertexCount = vcount;
	g.Triangles.VertexBuffer.StartAddress = ID3D12Resource_GetGPUVirtualAddress(vb_pool);
	g.Triangles.VertexBuffer.StrideInBytes = 12;

	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in_b = { 0 };
	in_b.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	in_b.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION |
		     D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
	in_b.NumDescs = 1; in_b.pGeometryDescs = &g;
	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO pi = { 0 };
	ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(c->dev5, &in_b, &pi);
	UINT64 raw_sz = RT_ALIGN(pi.ResultDataMaxSizeInBytes, 256);
	UINT64 scr_sz = RT_ALIGN(pi.ScratchDataSizeInBytes, 256);
	UINT64 slot_stride = RT_ALIGN(raw_sz, 256);

	if (rt_buf(c, &rt_default_heap, raw_sz * batch, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, &raw_buf) ||
	    rt_buf(c, &rt_default_heap, scr_sz * batch, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_COMMON, &scr_buf))
		goto out;

	D3D12_GPU_VIRTUAL_ADDRESS vb_va = ID3D12Resource_GetGPUVirtualAddress(vb_pool);
	D3D12_GPU_VIRTUAL_ADDRESS raw_va = ID3D12Resource_GetGPUVirtualAddress(raw_buf);
	D3D12_GPU_VIRTUAL_ADDRESS scr_va = ID3D12Resource_GetGPUVirtualAddress(scr_buf);
	D3D12_GPU_VIRTUAL_ADDRESS pool_va = ID3D12Resource_GetGPUVirtualAddress(pool_buf);

	/* Build a 4x4 grid of quads (32 tris) covering [0,1]x[0,1] once into vb_pool */
	float grid_verts[4 * 4 * 6 * 3];
	UINT vi = 0;
	for (UINT gy = 0; gy < grid_n; gy++) {
		for (UINT gx = 0; gx < grid_n; gx++) {
			float x0 = (float)gx / (float)grid_n, x1 = (float)(gx + 1u) / (float)grid_n;
			float y0 = (float)gy / (float)grid_n, y1 = (float)(gy + 1u) / (float)grid_n;
			float z = 0.01f * (float)((gx + gy) & 3u);
			float cell[18] = {
				x0, y0, z,  x1, y0, z,  x1, y1, z,
				x0, y0, z,  x1, y1, z,  x0, y1, z,
			};
			memcpy(&grid_verts[vi], cell, sizeof(cell));
			vi += 18u;
		}
	}
	{
		unsigned char *vp = NULL;
		ID3D12Resource_Map(vb_pool, 0, NULL, (void **)&vp);
		for (UINT k = 0; k < batch; k++)
			memcpy(vp + (size_t)k * vb_stride, grid_verts, sizeof(grid_verts));
		ID3D12Resource_Unmap(vb_pool, 0, NULL);
	}

	/* 2500 cycles stepping 256 bytes each build so every write overlaps prior entries
	 * without matching an exact previous VA (fault #5), then 16 live BLASes at the end. */
	UINT64 live_vas[16];
	memset(live_vas, 0, sizeof(live_vas));
	UINT64 max_pool_off = pool_bytes - slot_stride;
	UINT64 cur_off = 0;

	for (UINT cyc = 0; cyc < total_cycles; cyc += batch) {
		ID3D12CommandAllocator_Reset(alloc);
		ID3D12GraphicsCommandList4_Reset(cl, alloc, NULL);
		for (UINT k = 0; k < batch; k++) {
			UINT id = cyc + k;
			if (id >= total_cycles - live_n) {
				UINT slot = id - (total_cycles - live_n);
				cur_off = (UINT64)slot * slot_stride;
				live_vas[slot] = pool_va + cur_off;
			} else {
				cur_off = ((UINT64)id * 256u) % (max_pool_off ? max_pool_off : 256u);
				cur_off &= ~(UINT64)255u;
			}
			D3D12_RAYTRACING_GEOMETRY_DESC gk = g;
			gk.Triangles.VertexBuffer.StartAddress = vb_va + (UINT64)k * vb_stride;
			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd = { 0 };
			bd.DestAccelerationStructureData = raw_va + (UINT64)k * raw_sz;
			bd.ScratchAccelerationStructureData = scr_va + (UINT64)k * scr_sz;
			bd.Inputs = in_b; bd.Inputs.pGeometryDescs = &gk;
			ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &bd, 0, NULL);
			rt_uav_barrier(cl, raw_buf);
			ID3D12GraphicsCommandList4_CopyRaytracingAccelerationStructure(
				cl, pool_va + cur_off, bd.DestAccelerationStructureData,
				D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT);
			rt_uav_barrier(cl, pool_buf);
		}
		if (rt_run_list(c, cl, "rt_blas_pool_batch")) {
			printf("  FAIL: pool batch failed at cycle %u\n", cyc);
			goto out;
		}
	}

	/* Build 4x4 grid TLAS referencing the 16 live compacted pool entries */
	D3D12_RAYTRACING_INSTANCE_DESC insts[16];
	memset(insts, 0, sizeof(insts));
	for (UINT i = 0; i < live_n; i++) {
		UINT gx = i & 3u, gy = i >> 2;
		rt_set_identity_3x4(insts[i].Transform);
		insts[i].Transform[0][0] = 0.42f;
		insts[i].Transform[1][1] = 0.42f;
		insts[i].Transform[0][3] = -0.917f + (float)gx * 0.48f;
		insts[i].Transform[1][3] = 0.498f - (float)gy * 0.48f;
		insts[i].Transform[2][3] = 0.5f;
		insts[i].InstanceID = i;
		insts[i].InstanceMask = 0xFF;
		insts[i].AccelerationStructure = live_vas[i];
	}
	if (rt_build_tlas_n(c, insts, live_n, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE,
			    &inst_buf, &tlas) ||
	    rt_run_basic_trace(c, ID3D12Resource_GetGPUVirtualAddress(tlas.buf), w, h, 0xFF, px))
		goto out;

	/* Fault #10 sub-check: overlapping placed buffers in one heap; release outer bufA, trace inner bufB */
	bool ov_ok = false;
	D3D12_HEAP_DESC hdesc;
	memset(&hdesc, 0, sizeof(hdesc));
	hdesc.SizeInBytes = 1024u * 1024u;
	hdesc.Properties = rt_default_heap;
	hdesc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
	hdesc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
	if (SUCCEEDED(ID3D12Device_CreateHeap(c->dev, &hdesc, &IID_ID3D12Heap, (void **)&ov_heap))) {
		D3D12_RESOURCE_DESC rda = { D3D12_RESOURCE_DIMENSION_BUFFER, 0, 512u * 1024u, 1, 1, 1,
					    DXGI_FORMAT_UNKNOWN, { 1, 0 }, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
					    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
		D3D12_RESOURCE_DESC rdb = rda;
		rdb.Width = 256u * 1024u;
		if (SUCCEEDED(ID3D12Device_CreatePlacedResource(c->dev, ov_heap, 0, &rda,
								D3D12_RESOURCE_STATE_COMMON, NULL,
								&IID_ID3D12Resource, (void **)&ov_a)) &&
		    SUCCEEDED(ID3D12Device_CreatePlacedResource(c->dev, ov_heap, 0, &rdb,
								D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
								NULL, &IID_ID3D12Resource, (void **)&ov_b)) &&
		    rt_upload(c, rt_eng_quad, sizeof(rt_eng_quad), &ov_vb) == 0 &&
		    rt_buf(c, &rt_default_heap, scr_sz, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
			   D3D12_RESOURCE_STATE_COMMON, &ov_scr) == 0) {
			/* Build BLAS in ov_b while ov_a still lives, then release ov_a, then trace ov_b */
			D3D12_RAYTRACING_GEOMETRY_DESC og = g;
			og.Triangles.VertexCount = 6;
			og.Triangles.VertexBuffer.StartAddress = ID3D12Resource_GetGPUVirtualAddress(ov_vb);
			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC obd = { 0 };
			obd.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(ov_b);
			obd.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(ov_scr);
			obd.Inputs = in_b; obd.Inputs.pGeometryDescs = &og;
			ID3D12CommandAllocator_Reset(alloc);
			ID3D12GraphicsCommandList4_Reset(cl, alloc, NULL);
			ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &obd, 0, NULL);
			rt_uav_barrier(cl, ov_b);
			if (rt_run_list(c, cl, "rt_blas_pool_ov_build") == 0) {
				RT_RELEASE(ov_a); /* release overlapping outer buffer */
				D3D12_RAYTRACING_INSTANCE_DESC oi;
				memset(&oi, 0, sizeof(oi));
				rt_set_identity_3x4(oi.Transform);
				oi.Transform[0][0] = 1.6f; oi.Transform[1][1] = 1.6f;
				oi.Transform[0][3] = -0.8f; oi.Transform[1][3] = -0.8f; oi.Transform[2][3] = 0.5f;
				oi.InstanceMask = 0xFF;
				oi.AccelerationStructure = ID3D12Resource_GetGPUVirtualAddress(ov_b);
				if (rt_build_tlas_n(c, &oi, 1, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE,
						    &ov_inst, &ov_tlas) == 0 &&
				    rt_run_basic_trace(c, ID3D12Resource_GetGPUVirtualAddress(ov_tlas.buf),
						       w, h, 0xFF, px_ov) == 0) {
					UINT ohits = 0;
					for (UINT i = 0; i < w * h; i++)
						if ((px_ov[i] & 255u) > 80 || ((px_ov[i] >> 8) & 255u) > 80) ohits++;
					ov_ok = (ohits > 1000);
				}
			}
		}
	}

	query_proc_mem(&priv1, &hnd1);
	UINT hits = 0;
	for (UINT i = 0; i < w * h; i++)
		if ((px[i] & 255u) > 80 || ((px[i] >> 8) & 255u) > 80) hits++;
	bool ok = (hits > 1200 && ov_ok && ID3D12Device_GetDeviceRemovedReason(c->dev) == S_OK);
	char sum[224];
	snprintf(sum, sizeof(sum),
		 "cycles=%u live=%u hits=%u/%u placed_overlap=%d priv=%.1f->%.1fMB hnd=%lu->%lu result=%s",
		 total_cycles, live_n, hits, w * h, ov_ok ? 1 : 0, priv0, priv1,
		 (unsigned long)hnd0, (unsigned long)hnd1, ok ? "PASS" : "FAIL");
	rt_eng_save_out(c, "rt_blas_pool", w, h, px, sum);
	printf("  rt_blas_pool: %s\n", sum);
	rc = ok ? 0 : 1;
out:
	RT_RELEASE(cl); RT_RELEASE(alloc);
	RT_RELEASE(ov_inst); rt_free_as(&ov_tlas);
	RT_RELEASE(ov_scr); RT_RELEASE(ov_vb); RT_RELEASE(ov_b); RT_RELEASE(ov_a); RT_RELEASE(ov_heap);
	RT_RELEASE(inst_buf); rt_free_as(&tlas);
	RT_RELEASE(pool_buf); RT_RELEASE(scr_buf); RT_RELEASE(raw_buf); RT_RELEASE(vb_pool);
	free(px_ov); free(px);
	return rc;
}

/* =========================================================================
 * 6. rt_alias_mtq: aliasing-barrier DispatchRays + concurrent 2-queue AS replace
 * ========================================================================= */
struct mtq_worker_args {
	struct rt_ctx *c;
	ID3D12CommandQueue *q_comp;
	ID3D12Fence *fence;
	HANDLE ev;
	UINT iters;
	int err;
};

static DWORD WINAPI mtq_compute_worker(LPVOID param)
{
	struct mtq_worker_args *a = (struct mtq_worker_args *)param;
	ID3D12CommandAllocator *al = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	ID3D12Resource *vb = NULL, *b_raw = NULL, *b_scr = NULL, *b_cmp = NULL;
	UINT64 fval = 0;

	a->err = 1;
	if (FAILED(ID3D12Device_CreateCommandAllocator(a->c->dev, D3D12_COMMAND_LIST_TYPE_COMPUTE,
						       &IID_ID3D12CommandAllocator, (void **)&al)) ||
	    FAILED(ID3D12Device_CreateCommandList(a->c->dev, 0, D3D12_COMMAND_LIST_TYPE_COMPUTE, al, NULL,
						  &IID_ID3D12GraphicsCommandList4, (void **)&cl)))
		goto done;
	ID3D12GraphicsCommandList4_Close(cl);

	if (rt_upload(a->c, rt_eng_quad, sizeof(rt_eng_quad), &vb))
		goto done;
	D3D12_RAYTRACING_GEOMETRY_DESC g;
	memset(&g, 0, sizeof(g));
	g.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
	g.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
	g.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
	g.Triangles.VertexCount = 6;
	g.Triangles.VertexBuffer.StartAddress = ID3D12Resource_GetGPUVirtualAddress(vb);
	g.Triangles.VertexBuffer.StrideInBytes = 12;

	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in = { 0 };
	in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	in.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION;
	in.NumDescs = 1; in.pGeometryDescs = &g;
	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO pi = { 0 };
	ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(a->c->dev5, &in, &pi);
	UINT64 bsz = RT_ALIGN(pi.ResultDataMaxSizeInBytes, 256);
	UINT64 ssz = RT_ALIGN(pi.ScratchDataSizeInBytes, 256);

	if (rt_buf(a->c, &rt_default_heap, bsz, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, &b_raw) ||
	    rt_buf(a->c, &rt_default_heap, bsz, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, &b_cmp) ||
	    rt_buf(a->c, &rt_default_heap, ssz, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_COMMON, &b_scr))
		goto done;

	for (UINT i = 0; i < a->iters; i++) {
		ID3D12CommandAllocator_Reset(al);
		ID3D12GraphicsCommandList4_Reset(cl, al, NULL);
		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd = { 0 };
		bd.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(b_raw);
		bd.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(b_scr);
		bd.Inputs = in;
		ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &bd, 0, NULL);
		rt_uav_barrier(cl, b_raw);
		ID3D12GraphicsCommandList4_CopyRaytracingAccelerationStructure(
			cl, ID3D12Resource_GetGPUVirtualAddress(b_cmp), bd.DestAccelerationStructureData,
			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT);
		ID3D12GraphicsCommandList4_Close(cl);
		ID3D12CommandList *lists[1] = { (ID3D12CommandList *)cl };
		ID3D12CommandQueue_ExecuteCommandLists(a->q_comp, 1, lists);
		fval++;
		if (FAILED(ID3D12CommandQueue_Signal(a->q_comp, a->fence, fval)))
			goto done;
		if (ID3D12Fence_GetCompletedValue(a->fence) < fval) {
			ID3D12Fence_SetEventOnCompletion(a->fence, fval, a->ev);
			if (WaitForSingleObject(a->ev, a->c->timeout_ms) != WAIT_OBJECT_0 ||
			    ID3D12Fence_GetCompletedValue(a->fence) < fval)
				goto done;
		}
	}
	a->err = 0;
done:
	RT_RELEASE(b_cmp); RT_RELEASE(b_scr); RT_RELEASE(b_raw); RT_RELEASE(vb);
	RT_RELEASE(cl); RT_RELEASE(al);
	return (DWORD)a->err;
}

int case_rt_alias_mtq(struct rt_ctx *c)
{
	const UINT w = 64, h = 64, alias_iters = 8, mtq_iters = 32;
	struct rt_bench_mesh mesh_hi = { 0 }, mesh_lo = { 0 };
	ID3D12RootSignature *rs = NULL;
	ID3D12StateObject *so = NULL;
	ID3D12StateObjectProperties *props = NULL;
	ID3D12Resource *rg_w = NULL, *rg_r = NULL, *ms = NULL, *hg = NULL;
	ID3D12Resource *vb_hi = NULL, *ib_hi = NULL, *vb_lo = NULL, *ib_lo = NULL;
	ID3D12Resource *blas_x = NULL, *scr_x = NULL, *inst_buf = NULL, *dummy_in = NULL;
	ID3D12Heap *alias_heap = NULL;
	ID3D12Resource *buf_a = NULL, *buf_b = NULL, *out_buf = NULL;
	ID3D12CommandQueue *q_comp = NULL;
	ID3D12Fence *f_comp = NULL;
	HANDLE ev_comp = NULL;
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	struct rt_as_buf tlas = { 0 };
	UINT *px_ref = (UINT *)calloc((size_t)w * h, sizeof(UINT));
	UINT *px_alias = (UINT *)calloc((size_t)w * h, sizeof(UINT));
	UINT *px_mtq = (UINT *)calloc((size_t)w * h, sizeof(UINT));
	UINT *px_comb = (UINT *)calloc((size_t)(w * 2u) * h, sizeof(UINT));
	int rc = 1;

	if (!px_ref || !px_alias || !px_mtq || !px_comb || !c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0)) {
		printf("  FAIL: DXR 1.0 required\n");
		goto out;
	}
	if (rt_bench_build_static(10000u, &mesh_hi) ||
	    rt_bench_build_static(400u, &mesh_lo) ||
	    rt_make_review_rs(c, &rs))
		goto out;

	D3D12_EXPORT_DESC exps[4] = {
		{ L"AliasWriteRG", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"AliasReadRG",  NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"AliasMiss",    NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"AliasCH",      NULL, D3D12_EXPORT_FLAG_NONE },
	};
	D3D12_DXIL_LIBRARY_DESC lib = { { rt_lib_review, sizeof(rt_lib_review) }, 4, exps };
	D3D12_HIT_GROUP_DESC h0 = { L"HitAlias", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"AliasCH", NULL };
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

	const WCHAR *rw_n[1] = { L"AliasWriteRG" }, *rr_n[1] = { L"AliasReadRG" };
	const WCHAR *ms_n[1] = { L"AliasMiss" }, *hg_n[1] = { L"HitAlias" };
	UINT zero4[4] = { 0, 0, 0, 0 };
	if (rt_fill_sbt(c, props, rw_n, NULL, 0, 1, &rg_w) ||
	    rt_fill_sbt(c, props, rr_n, NULL, 0, 1, &rg_r) ||
	    rt_fill_sbt(c, props, ms_n, NULL, 0, 1, &ms) ||
	    rt_fill_sbt(c, props, hg_n, NULL, 0, 1, &hg) ||
	    rt_bench_upload_default(c, mesh_hi.verts, (UINT64)mesh_hi.vcount * 12u, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &vb_hi) ||
	    rt_bench_upload_default(c, mesh_hi.indices, (UINT64)mesh_hi.icount * 4u, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &ib_hi) ||
	    rt_bench_upload_default(c, mesh_lo.verts, (UINT64)mesh_lo.vcount * 12u, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &vb_lo) ||
	    rt_bench_upload_default(c, mesh_lo.indices, (UINT64)mesh_lo.icount * 4u, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &ib_lo) ||
	    rt_bench_upload_default(c, zero4, sizeof(zero4), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &dummy_in) ||
	    rt_buf(c, &rt_default_heap, (UINT64)w * h * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &out_buf) ||
	    rt_alloc_list(c, &alloc, &cl))
		goto out;
	ID3D12GraphicsCommandList4_Close(cl);

	D3D12_RAYTRACING_GEOMETRY_DESC g_hi, g_lo;
	rt_bench_set_tri_geom(&g_hi, vb_hi, mesh_hi.vcount, ib_hi, mesh_hi.icount);
	rt_bench_set_tri_geom(&g_lo, vb_lo, mesh_lo.vcount, ib_lo, mesh_lo.icount);
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in_hi = { 0 }, in_lo = { 0 };
	in_hi.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	in_hi.NumDescs = 1; in_hi.pGeometryDescs = &g_hi;
	in_lo.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	in_lo.NumDescs = 1; in_lo.pGeometryDescs = &g_lo;
	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO pi_hi = { 0 }, pi_lo = { 0 };
	ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(c->dev5, &in_hi, &pi_hi);
	ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(c->dev5, &in_lo, &pi_lo);
	UINT64 bx_sz = RT_ALIGN(pi_hi.ResultDataMaxSizeInBytes > pi_lo.ResultDataMaxSizeInBytes
				? pi_hi.ResultDataMaxSizeInBytes : pi_lo.ResultDataMaxSizeInBytes, 256);
	UINT64 sx_sz = RT_ALIGN(pi_hi.ScratchDataSizeInBytes > pi_lo.ScratchDataSizeInBytes
				? pi_hi.ScratchDataSizeInBytes : pi_lo.ScratchDataSizeInBytes, 256);
	if (rt_buf(c, &rt_default_heap, bx_sz, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, &blas_x) ||
	    rt_buf(c, &rt_default_heap, sx_sz, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_COMMON, &scr_x))
		goto out;

	/* Build initial blas_x (hi) + TLAS */
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd_hi = { 0 }, bd_lo = { 0 };
	bd_hi.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(blas_x);
	bd_hi.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(scr_x);
	bd_hi.Inputs = in_hi;
	bd_lo = bd_hi; bd_lo.Inputs = in_lo;
	ID3D12CommandAllocator_Reset(alloc);
	ID3D12GraphicsCommandList4_Reset(cl, alloc, NULL);
	ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &bd_hi, 0, NULL);
	rt_uav_barrier(cl, blas_x);
	if (rt_run_list(c, cl, "rt_alias_init_blas"))
		goto out;

	D3D12_RAYTRACING_INSTANCE_DESC inst;
	memset(&inst, 0, sizeof(inst));
	rt_set_identity_3x4(inst.Transform);
	inst.Transform[0][0] = 0.28f; inst.Transform[1][1] = 0.28f; inst.Transform[2][2] = 0.28f;
	inst.Transform[1][3] = -0.25f; inst.Transform[2][3] = 0.5f;
	inst.InstanceMask = 0xFF;
	inst.AccelerationStructure = ID3D12Resource_GetGPUVirtualAddress(blas_x);
	if (rt_build_tlas_n(c, &inst, 1, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &inst_buf, &tlas))
		goto out;

	/* Place buf_a and buf_b at offset 0 in alias_heap */
	D3D12_HEAP_DESC hd = { 256u * 1024u, rt_default_heap, D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT,
			       D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS };
	D3D12_RESOURCE_DESC bd_buf = { D3D12_RESOURCE_DIMENSION_BUFFER, 0, (UINT64)w * h * 4, 1, 1, 1,
				       DXGI_FORMAT_UNKNOWN, { 1, 0 }, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
				       D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
	if (FAILED(ID3D12Device_CreateHeap(c->dev, &hd, &IID_ID3D12Heap, (void **)&alias_heap)) ||
	    FAILED(ID3D12Device_CreatePlacedResource(c->dev, alias_heap, 0, &bd_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
						     NULL, &IID_ID3D12Resource, (void **)&buf_a)) ||
	    FAILED(ID3D12Device_CreatePlacedResource(c->dev, alias_heap, 0, &bd_buf, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
						     NULL, &IID_ID3D12Resource, (void **)&buf_b)))
		goto out;

	D3D12_DISPATCH_RAYS_DESC dr;
	memset(&dr, 0, sizeof(dr));
	dr.RayGenerationShaderRecord.SizeInBytes = RT_SBT_STRIDE;
	dr.MissShaderTable.StartAddress = ID3D12Resource_GetGPUVirtualAddress(ms);
	dr.MissShaderTable.SizeInBytes = RT_SBT_STRIDE; dr.MissShaderTable.StrideInBytes = RT_SBT_STRIDE;
	dr.HitGroupTable.StartAddress = ID3D12Resource_GetGPUVirtualAddress(hg);
	dr.HitGroupTable.SizeInBytes = RT_SBT_STRIDE; dr.HitGroupTable.StrideInBytes = RT_SBT_STRIDE;
	dr.Width = w; dr.Height = h; dr.Depth = 1;

	/* Sub-test A reference: two separate CLs with CPU fence wait in between */
	UINT consts[4] = { w, h, 0xFFu, alias_iters - 1u };
	ID3D12CommandAllocator_Reset(alloc);
	ID3D12GraphicsCommandList4_Reset(cl, alloc, NULL);
	ID3D12GraphicsCommandList4_SetPipelineState1(cl, so);
	ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
	ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 0, ID3D12Resource_GetGPUVirtualAddress(tlas.buf));
	ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(buf_a));
	ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 2, 4, consts, 0);
	ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 3, ID3D12Resource_GetGPUVirtualAddress(dummy_in));
	dr.RayGenerationShaderRecord.StartAddress = ID3D12Resource_GetGPUVirtualAddress(rg_w);
	ID3D12GraphicsCommandList4_DispatchRays(cl, &dr);
	if (rt_run_list(c, cl, "rt_alias_ref1"))
		goto out;

	ID3D12CommandAllocator_Reset(alloc);
	ID3D12GraphicsCommandList4_Reset(cl, alloc, NULL);
	ID3D12GraphicsCommandList4_SetPipelineState1(cl, so);
	ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
	ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 0, ID3D12Resource_GetGPUVirtualAddress(tlas.buf));
	ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(out_buf));
	ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 2, 4, consts, 0);
	ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 3, ID3D12Resource_GetGPUVirtualAddress(buf_b));
	dr.RayGenerationShaderRecord.StartAddress = ID3D12Resource_GetGPUVirtualAddress(rg_r);
	ID3D12GraphicsCommandList4_DispatchRays(cl, &dr);
	rt_uav_barrier(cl, out_buf);
	if (rt_run_list(c, cl, "rt_alias_ref2") ||
	    rt_readback(c, out_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, (UINT64)w * h * 4, px_ref))
		goto out;

	/* Sub-test A actual: TWO DispatchRays in ONE CL separated ONLY by D3D12_RESOURCE_BARRIER_TYPE_ALIASING */
	UINT alias_diff = 0;
	for (UINT it = 0; it < alias_iters; it++) {
		UINT ic[4] = { w, h, 0xFFu, it };
		ID3D12CommandAllocator_Reset(alloc);
		ID3D12GraphicsCommandList4_Reset(cl, alloc, NULL);
		ID3D12GraphicsCommandList4_SetPipelineState1(cl, so);
		ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 0, ID3D12Resource_GetGPUVirtualAddress(tlas.buf));
		ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(buf_a));
		ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 2, 4, ic, 0);
		ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 3, ID3D12Resource_GetGPUVirtualAddress(dummy_in));
		dr.RayGenerationShaderRecord.StartAddress = ID3D12Resource_GetGPUVirtualAddress(rg_w);
		ID3D12GraphicsCommandList4_DispatchRays(cl, &dr);

		/* ONLY an aliasing barrier (no UAV barrier!) */
		D3D12_RESOURCE_BARRIER ab;
		memset(&ab, 0, sizeof(ab));
		ab.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
		ab.Aliasing.pResourceBefore = buf_a;
		ab.Aliasing.pResourceAfter = buf_b;
		ID3D12GraphicsCommandList4_ResourceBarrier(cl, 1, &ab);

		ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(out_buf));
		ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 3, ID3D12Resource_GetGPUVirtualAddress(buf_b));
		dr.RayGenerationShaderRecord.StartAddress = ID3D12Resource_GetGPUVirtualAddress(rg_r);
		ID3D12GraphicsCommandList4_DispatchRays(cl, &dr);
		rt_uav_barrier(cl, out_buf);
		if (rt_run_list(c, cl, "rt_alias_pair"))
			goto out;
	}
	if (rt_readback(c, out_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, (UINT64)w * h * 4, px_alias))
		goto out;
	for (UINT i = 0; i < w * h; i++)
		if (px_alias[i] != px_ref[i]) alias_diff++;

	/* Sub-test B: concurrent DIRECT + COMPUTE queues while blas_x is replaced with changing sizes */
	D3D12_COMMAND_QUEUE_DESC qd = { D3D12_COMMAND_LIST_TYPE_COMPUTE, 0, 0, 0 };
	if (FAILED(ID3D12Device_CreateCommandQueue(c->dev, &qd, &IID_ID3D12CommandQueue, (void **)&q_comp)) ||
	    FAILED(ID3D12Device_CreateFence(c->dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&f_comp)))
		goto out;
	ev_comp = CreateEventW(NULL, FALSE, FALSE, NULL);
	if (!ev_comp) goto out;

	struct mtq_worker_args wa = { c, q_comp, f_comp, ev_comp, mtq_iters, 1 };
	HANDLE thr = CreateThread(NULL, 0, mtq_compute_worker, &wa, 0, NULL);
	if (!thr) goto out;

	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC td = { 0 };
	td.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(tlas.buf);
	td.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(tlas.scratch);
	td.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
	td.Inputs.NumDescs = 1;
	td.Inputs.InstanceDescs = ID3D12Resource_GetGPUVirtualAddress(inst_buf);

	int direct_err = 0;
	for (UINT it = 0; it < mtq_iters; it++) {
		UINT mc[4] = { w, h, 0xFFu, it };
		ID3D12CommandAllocator_Reset(alloc);
		ID3D12GraphicsCommandList4_Reset(cl, alloc, NULL);
		/* Trace current blas_x, then replace blas_x at same address with different size, rebuild TLAS, trace again */
		ID3D12GraphicsCommandList4_SetPipelineState1(cl, so);
		ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 0, ID3D12Resource_GetGPUVirtualAddress(tlas.buf));
		ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(out_buf));
		ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 2, 4, mc, 0);
		ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 3, ID3D12Resource_GetGPUVirtualAddress(dummy_in));
		dr.RayGenerationShaderRecord.StartAddress = ID3D12Resource_GetGPUVirtualAddress(rg_w);
		ID3D12GraphicsCommandList4_DispatchRays(cl, &dr);
		rt_uav_barrier(cl, out_buf);

		ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, (it & 1u) ? &bd_hi : &bd_lo, 0, NULL);
		rt_uav_barrier(cl, blas_x);
		ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &td, 0, NULL);
		rt_uav_barrier(cl, tlas.buf);

		ID3D12GraphicsCommandList4_SetPipelineState1(cl, so);
		ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
		ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 0, ID3D12Resource_GetGPUVirtualAddress(tlas.buf));
		ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(out_buf));
		ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 2, 4, mc, 0);
		ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 3, ID3D12Resource_GetGPUVirtualAddress(dummy_in));
		ID3D12GraphicsCommandList4_DispatchRays(cl, &dr);
		rt_uav_barrier(cl, out_buf);
		if (rt_run_list(c, cl, "rt_alias_mtq_direct")) {
			direct_err = 1;
			break;
		}
	}
	WaitForSingleObject(thr, c->timeout_ms * 2u);
	CloseHandle(thr);

	if (direct_err == 0)
		rt_readback(c, out_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, (UINT64)w * h * 4, px_mtq);

	for (UINT y = 0; y < h; y++) {
		memcpy(px_comb + (size_t)y * (w * 2u), px_alias + (size_t)y * w, (size_t)w * 4);
		memcpy(px_comb + (size_t)y * (w * 2u) + w, px_mtq + (size_t)y * w, (size_t)w * 4);
	}
	HRESULT dev_rem = ID3D12Device_GetDeviceRemovedReason(c->dev);
	bool ok = (alias_diff == 0 && direct_err == 0 && wa.err == 0 && dev_rem == S_OK);
	char sum[192];
	snprintf(sum, sizeof(sum), "alias_diff=%u/%u direct_err=%d comp_err=%d dev_rem=0x%08lx result=%s",
		 alias_diff, w * h, direct_err, wa.err, (unsigned long)dev_rem, ok ? "PASS" : "FAIL");
	rt_eng_save_out(c, "rt_alias_mtq", w * 2u, h, px_comb, sum);
	printf("  rt_alias_mtq: %s\n", sum);
	rc = ok ? 0 : 1;
out:
	if (ev_comp) CloseHandle(ev_comp);
	RT_RELEASE(f_comp); RT_RELEASE(q_comp);
	RT_RELEASE(cl); RT_RELEASE(alloc);
	RT_RELEASE(out_buf); RT_RELEASE(buf_b); RT_RELEASE(buf_a); RT_RELEASE(alias_heap);
	RT_RELEASE(inst_buf); rt_free_as(&tlas);
	RT_RELEASE(scr_x); RT_RELEASE(blas_x);
	RT_RELEASE(dummy_in); RT_RELEASE(ib_lo); RT_RELEASE(vb_lo); RT_RELEASE(ib_hi); RT_RELEASE(vb_hi);
	RT_RELEASE(hg); RT_RELEASE(ms); RT_RELEASE(rg_r); RT_RELEASE(rg_w);
	RT_RELEASE(props); RT_RELEASE(so); RT_RELEASE(rs);
	rt_bench_mesh_free(&mesh_lo); rt_bench_mesh_free(&mesh_hi);
	free(px_comb); free(px_mtq); free(px_alias); free(px_ref);
	return rc;
}
