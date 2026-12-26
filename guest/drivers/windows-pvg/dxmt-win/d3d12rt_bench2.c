// SPDX-License-Identifier: MIT
//
// Extra DXR benchmarks for d3d12rt:
//   - bench_rec: real recursion depth 4 + 80-byte payload + callable shader
//     over 4 full-screen tessellated planes (100% of pixels traverse all 4
//     recursion depths with stack-preservation checksum verification).
//   - bench_cpu: CPU-bound DXR frame with many small BLAS/TLAS updates and
//     many small DispatchRays per frame (reports record_ms, submit_ms,
//     cpu_ms, and end-to-end wall_ms per frame).

#include "d3d12rt.h"
#include "rt/rt_shaders.h"

#define BENCH2_MAX_RUNS 15u

static int cmp_dbl2(const void *a, const void *b)
{
	double da = *(const double *)a, db = *(const double *)b;
	return (da > db) - (da < db);
}

static void med_spread(const double *vals, UINT n, double *med, double *lo, double *hi)
{
	double tmp[BENCH2_MAX_RUNS];
	UINT k = n > BENCH2_MAX_RUNS ? BENCH2_MAX_RUNS : n;

	memcpy(tmp, vals, (size_t)k * sizeof(double));
	qsort(tmp, k, sizeof(double), cmp_dbl2);
	*lo = tmp[0];
	*hi = tmp[k - 1];
	*med = (k & 1u) ? tmp[k / 2] : 0.5 * (tmp[k / 2 - 1] + tmp[k / 2]);
}

/* =========================================================================
 * 1. bench_rec: real recursion depth 4 + 80-byte heavy payload + callable
 * ========================================================================= */
static int build_grid_mesh(UINT grid, struct rt_bench_mesh *m)
{
	UINT vside = grid + 1u;
	memset(m, 0, sizeof(*m));
	m->verts = (float *)malloc((size_t)vside * vside * 3 * sizeof(float));
	m->indices = (UINT *)malloc((size_t)grid * grid * 6 * sizeof(UINT));
	if (!m->verts || !m->indices) {
		rt_bench_mesh_free(m);
		return 1;
	}
	/* Span [-2, 2]^2 so every primary & depth 1..3 offset ray hits all 4 planes. */
	for (UINT y = 0; y <= grid; y++) {
		float fy = -2.0f + 4.0f * (float)y / (float)grid;
		for (UINT x = 0; x <= grid; x++) {
			float fx = -2.0f + 4.0f * (float)x / (float)grid;
			float *vp = m->verts + (size_t)(m->vcount++) * 3;
			vp[0] = fx;
			vp[1] = fy;
			vp[2] = 0.0f;
		}
	}
	for (UINT y = 0; y < grid; y++) {
		for (UINT x = 0; x < grid; x++) {
			UINT v00 = y * vside + x;
			UINT v10 = v00 + 1u;
			UINT v01 = v00 + vside;
			UINT v11 = v01 + 1u;
			m->indices[m->icount++] = v00;
			m->indices[m->icount++] = v10;
			m->indices[m->icount++] = v11;
			m->indices[m->icount++] = v00;
			m->indices[m->icount++] = v11;
			m->indices[m->icount++] = v01;
		}
	}
	return 0;
}

static int run_rec_batch(struct rt_ctx *c, ID3D12CommandAllocator *alloc,
			 ID3D12GraphicsCommandList4 *cl, ID3D12StateObject *so,
			 ID3D12RootSignature *grs, D3D12_GPU_VIRTUAL_ADDRESS tlas_va,
			 ID3D12Resource *out_buf, const D3D12_DISPATCH_RAYS_DESC *dr,
			 UINT w, UINT h, UINT depth, UINT count,
			 ID3D12QueryHeap *qheap, ID3D12Resource *q_rb,
			 double *fence_ms, double *gpu_ms)
{
	UINT cb[4] = { w, h, 0xFF, depth };
	ID3D12CommandList *lists[1] = { (ID3D12CommandList *)cl };

	RT_CHECK("Reset(alloc)", ID3D12CommandAllocator_Reset(alloc));
	RT_CHECK("Reset(cl)", ID3D12GraphicsCommandList4_Reset(cl, alloc, NULL));
	ID3D12GraphicsCommandList4_SetPipelineState1(cl, so);
	ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, grs);
	ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 0, tlas_va);
	ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(
		cl, 1, ID3D12Resource_GetGPUVirtualAddress(out_buf));
	ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 2, 4, cb, 0);

	ID3D12GraphicsCommandList4_EndQuery(cl, qheap, D3D12_QUERY_TYPE_TIMESTAMP, 0);
	for (UINT i = 0; i < count; i++) {
		ID3D12GraphicsCommandList4_DispatchRays(cl, dr);
		rt_uav_barrier(cl, out_buf);
	}
	ID3D12GraphicsCommandList4_EndQuery(cl, qheap, D3D12_QUERY_TYPE_TIMESTAMP, 1);
	ID3D12GraphicsCommandList4_ResolveQueryData(cl, qheap, D3D12_QUERY_TYPE_TIMESTAMP,
						    0, 2, q_rb, 0);
	RT_CHECK("Close(bench_rec)", ID3D12GraphicsCommandList4_Close(cl));

	double t0 = rt_now_ms();
	ID3D12CommandQueue_ExecuteCommandLists(c->queue, 1, lists);
	RT_CHECK("Signal(bench_rec)",
		 ID3D12CommandQueue_Signal(c->queue, c->fence, ++c->fence_value));
	if (rt_wait(c, c->fence_value, "bench_rec"))
		return 1;
	*fence_ms = rt_now_ms() - t0;

	if (gpu_ms) {
		double inv_ms = c->env.ts_freq ? (1000.0 / (double)c->env.ts_freq) : 0.0;
		UINT64 *ts = NULL;
		ID3D12Resource_Map(q_rb, 0, NULL, (void **)&ts);
		*gpu_ms = (ts[1] >= ts[0]) ? (double)(ts[1] - ts[0]) * inv_ms : 0.0;
		ID3D12Resource_Unmap(q_rb, 0, NULL);
	}
	return 0;
}

int case_bench_rec(struct rt_ctx *c, int argc, char **argv)
{
	UINT w = 1280, h = 720, grid = 64, depth = 4, runs = 3, batch_ms = 200;
	struct rt_bench_mesh mesh = { 0 };
	ID3D12Resource *vb = NULL, *ib = NULL, *inst_buf = NULL, *out_buf = NULL;
	ID3D12Resource *rg = NULL, *ms = NULL, *hg = NULL, *call = NULL, *q_rb = NULL;
	ID3D12QueryHeap *qheap = NULL;
	struct rt_as_buf blas = { 0 }, tlas = { 0 };
	ID3D12RootSignature *grs = NULL;
	ID3D12StateObject *so = NULL;
	ID3D12StateObjectProperties *props = NULL;
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	UINT *px = NULL;
	int rc = 1;

	if (!c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0)) {
		printf("  FAIL: DXR not supported\n");
		return 1;
	}
	for (int i = 0; i < argc; i++) {
		if (!strcmp(argv[i], "--res") && i + 1 < argc)
			sscanf(argv[++i], "%ux%u", &w, &h);
		else if (!strcmp(argv[i], "--grid") && i + 1 < argc)
			grid = (UINT)strtoul(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--depth") && i + 1 < argc)
			depth = (UINT)strtoul(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--runs") && i + 1 < argc)
			runs = (UINT)strtoul(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--batch-ms") && i + 1 < argc)
			batch_ms = (UINT)strtoul(argv[++i], NULL, 10);
	}
	if (grid < 1) grid = 1;
	if (depth < 1) depth = 1;
	if (depth > 4) depth = 4;
	if (runs < 1) runs = 1;
	if (runs > BENCH2_MAX_RUNS) runs = BENCH2_MAX_RUNS;

	if (build_grid_mesh(grid, &mesh) ||
	    rt_bench_upload_default(c, mesh.verts, (UINT64)mesh.vcount * 12,
				    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &vb) ||
	    rt_bench_upload_default(c, mesh.indices, (UINT64)mesh.icount * 4,
				    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &ib))
		goto out;

	D3D12_RAYTRACING_GEOMETRY_DESC g;
	memset(&g, 0, sizeof(g));
	rt_bench_set_tri_geom(&g, vb, mesh.vcount, ib, mesh.icount);

	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in_b = { 0 }, in_t = { 0 };
	in_b.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	in_b.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
	in_b.NumDescs = 1; in_b.pGeometryDescs = &g;
	in_t.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
	in_t.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
	in_t.NumDescs = 4;

	if (rt_bench_alloc_as(c, &in_b, &blas) || rt_bench_alloc_as(c, &in_t, &tlas))
		goto out;

	D3D12_RAYTRACING_INSTANCE_DESC insts[4];
	memset(insts, 0, sizeof(insts));
	D3D12_GPU_VIRTUAL_ADDRESS blas_va = ID3D12Resource_GetGPUVirtualAddress(blas.buf);
	for (UINT i = 0; i < 4; i++) {
		rt_set_identity_3x4(insts[i].Transform);
		insts[i].Transform[2][3] = 0.5f + (float)i;
		insts[i].InstanceID = i;
		insts[i].InstanceMask = 0xFF;
		insts[i].AccelerationStructure = blas_va;
	}
	if (rt_upload(c, insts, sizeof(insts), &inst_buf))
		goto out;
	in_t.InstanceDescs = ID3D12Resource_GetGPUVirtualAddress(inst_buf);

	if (rt_alloc_list(c, &alloc, &cl))
		goto out;
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd = { 0 }, td = { 0 };
	bd.DestAccelerationStructureData = blas_va;
	bd.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(blas.scratch);
	bd.Inputs = in_b;
	ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &bd, 0, NULL);
	rt_uav_barrier(cl, blas.buf);
	td.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(tlas.buf);
	td.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(tlas.scratch);
	td.Inputs = in_t;
	ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &td, 0, NULL);
	rt_uav_barrier(cl, tlas.buf);
	if (rt_run_list(c, cl, "bench_rec_as"))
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
	D3D12_RAYTRACING_PIPELINE_CONFIG pc = { depth };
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
		printf("  FAIL: CreateStateObject(bench_rec) failed\n");
		goto out;
	}
	const WCHAR *rg_n[1] = { L"BigPayloadRG" }, *ms_n[1] = { L"BigPayloadMiss" };
	const WCHAR *hg_n[1] = { L"HitBigPayload" }, *cl_n[1] = { L"BigPayloadCall" };
	if (rt_fill_sbt(c, props, rg_n, NULL, 0, 1, &rg) ||
	    rt_fill_sbt(c, props, ms_n, NULL, 0, 1, &ms) ||
	    rt_fill_sbt(c, props, hg_n, NULL, 0, 1, &hg) ||
	    rt_fill_sbt(c, props, cl_n, NULL, 0, 1, &call))
		goto out;

	D3D12_QUERY_HEAP_DESC qhd = { D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 0 };
	if (FAILED(ID3D12Device_CreateQueryHeap(c->dev, &qhd, &IID_ID3D12QueryHeap, (void **)&qheap)) ||
	    rt_buf(c, &rt_readback_heap, 2 * sizeof(UINT64), D3D12_RESOURCE_FLAG_NONE,
		   D3D12_RESOURCE_STATE_COPY_DEST, &q_rb) ||
	    rt_buf(c, &rt_default_heap, (UINT64)w * h * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &out_buf))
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
	dr.CallableShaderTable.StartAddress = ID3D12Resource_GetGPUVirtualAddress(call);
	dr.CallableShaderTable.SizeInBytes = RT_SBT_STRIDE;
	dr.CallableShaderTable.StrideInBytes = RT_SBT_STRIDE;
	dr.Width = w; dr.Height = h; dr.Depth = 1;

	D3D12_GPU_VIRTUAL_ADDRESS tlas_va = ID3D12Resource_GetGPUVirtualAddress(tlas.buf);

	/* Warm-up + batch calibration (excluded from measured runs) */
	UINT n = 1, max_batch = 256;
	double probe = 0.0, gprobe = 0.0;
	if (run_rec_batch(c, alloc, cl, so, grs, tlas_va, out_buf, &dr, w, h, depth, 1,
			  qheap, q_rb, &probe, &gprobe))
		goto out;
	if (batch_ms > 0) {
		while (probe < (double)batch_ms * 0.65 && n < max_batch) {
			double scale = (double)batch_ms / (probe > 0.05 ? probe : 0.05);
			UINT next_n = (UINT)ceil((double)n * scale);
			UINT min_step = (probe < (double)batch_ms * 0.25) ? (n * 2u) : (n + 1u);
			UINT max_step = n * 8u;
			if (next_n < min_step) next_n = min_step;
			if (next_n > max_step) next_n = max_step;
			if (next_n > max_batch) next_n = max_batch;
			if (next_n <= n) break;
			n = next_n;
			if (run_rec_batch(c, alloc, cl, so, grs, tlas_va, out_buf, &dr, w, h, depth, n,
					  qheap, q_rb, &probe, &gprobe))
				goto out;
			if (probe >= (double)batch_ms * 1.5) break;
		}
	}

	double f_ms[BENCH2_MAX_RUNS], g_ms[BENCH2_MAX_RUNS], mrps[BENCH2_MAX_RUNS];
	double total_rays = (double)w * (double)h * (double)depth;
	for (UINT r = 0; r < runs; r++) {
		double fm = 0.0, gm = 0.0;
		if (run_rec_batch(c, alloc, cl, so, grs, tlas_va, out_buf, &dr, w, h, depth, n,
				  qheap, q_rb, &fm, &gm))
			goto out;
		f_ms[r] = fm / (double)n;
		g_ms[r] = gm / (double)n;
		mrps[r] = f_ms[r] > 0.0 ? (total_rays / (f_ms[r] * 1000.0)) : 0.0;
	}

	/* Verify payload/stack integrity on output buffer */
	px = (UINT *)malloc((size_t)w * h * sizeof(UINT));
	if (!px || rt_readback(c, out_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, (UINT64)w * h * 4, px))
		goto out;
	UINT bad_px = 0, lit_px = 0;
	for (UINT i = 0; i < w * h; i++) {
		UINT r = px[i] & 255u, gch = (px[i] >> 8) & 255u, b = (px[i] >> 16) & 255u;
		if (r > 240 && gch < 15 && b > 240) bad_px++;
		if (r > 60 && gch > 40) lit_px++;
	}

	double fm_med, fm_lo, fm_hi, gm_med, gm_lo, gm_hi, mr_med, mr_lo, mr_hi;
	med_spread(f_ms, runs, &fm_med, &fm_lo, &fm_hi);
	med_spread(g_ms, runs, &gm_med, &gm_lo, &gm_hi);
	med_spread(mrps, runs, &mr_med, &mr_lo, &mr_hi);
	UINT total_tris = (mesh.icount / 3u) * 4u;

	printf("  bench_rec res=%ux%u tris=%u depth=%u payload=80B (N=%u runs=%u):\n",
	       w, h, total_tris, depth, n, runs);
	printf("    fence_ms: %.3f (%.3f..%.3f) | %.2f Mrays/s (%.2f..%.2f)\n",
	       fm_med, fm_lo, fm_hi, mr_med, mr_lo, mr_hi);
	printf("    gpu_ms:   %.3f (%.3f..%.3f)\n", gm_med, gm_lo, gm_hi);
	printf("    verify:   bad_checksum_px=%u lit_px=%u/%u\n", bad_px, lit_px, w * h);
	fflush(stdout);

	char txt_path[MAX_PATH], csv_path[MAX_PATH];
	rt_out_path(c, "bench_rec", "txt", txt_path, sizeof(txt_path));
	rt_out_path(c, "bench_rec", "csv", csv_path, sizeof(csv_path));
	FILE *tf = fopen(txt_path, "w");
	if (tf) {
		rt_print_env(&c->env, tf);
		fprintf(tf,
			"res=%ux%u tris=%u depth=%u payload_bytes=80 batch_n=%u runs=%u\n"
			"fence_ms=%.3f (%.3f..%.3f)\nfence_mrays_s=%.2f (%.2f..%.2f)\n"
			"gpu_ms=%.3f (%.3f..%.3f)\nbad_checksum_px=%u lit_px=%u\n",
			w, h, total_tris, depth, n, runs,
			fm_med, fm_lo, fm_hi, mr_med, mr_lo, mr_hi,
			gm_med, gm_lo, gm_hi, bad_px, lit_px);
		fclose(tf);
	}
	FILE *cf = fopen(csv_path, "w");
	if (cf) {
		fprintf(cf,
			"arch,mode,tris,width,height,depth,payload_bytes,runs,batch_n,"
			"fence_ms,fence_spread,fence_mrays_s,fence_mrays_spread,"
			"gpu_ms,gpu_spread,bad_checksum_px\n");
		fprintf(cf,
			"%s,%s,%u,%u,%u,%u,80,%u,%u,%.3f,%.3f,%.2f,%.2f,%.3f,%.3f,%u\n",
			c->env.arch, c->env.mode, total_tris, w, h, depth, runs, n,
			fm_med, fm_hi - fm_lo, mr_med, mr_hi - mr_lo,
			gm_med, gm_hi - gm_lo, bad_px);
		fclose(cf);
	}
	if (bad_px > 0 || lit_px < (w * h) / 2) {
		printf("  FAIL: checksum/coverage check failed (bad=%u lit=%u)\n", bad_px, lit_px);
		goto out;
	}
	rc = 0;
out:
	free(px);
	RT_RELEASE(cl); RT_RELEASE(alloc);
	RT_RELEASE(out_buf); RT_RELEASE(q_rb); RT_RELEASE(qheap);
	RT_RELEASE(call); RT_RELEASE(hg); RT_RELEASE(ms); RT_RELEASE(rg);
	RT_RELEASE(props); RT_RELEASE(so); RT_RELEASE(grs);
	RT_RELEASE(inst_buf); RT_RELEASE(ib); RT_RELEASE(vb);
	rt_free_as(&tlas); rt_free_as(&blas);
	rt_bench_mesh_free(&mesh);
	return rc;
}

/* =========================================================================
 * 2. bench_cpu: many small BLAS/TLAS updates + many small DispatchRays/frame
 * ========================================================================= */
#define CPU_VB_STRIDE 256u /* 6 vertices * 12B = 72B, padded to 256B per BLAS */

static const float g_cpu_quad[18] = {
	-0.12f, -0.12f, 0.0f,   0.12f, -0.12f, 0.0f,   0.12f,  0.12f, 0.0f,
	-0.12f, -0.12f, 0.0f,   0.12f,  0.12f, 0.0f,  -0.12f,  0.12f, 0.0f,
};

int case_bench_cpu(struct rt_ctx *c, int argc, char **argv)
{
	UINT n_upd = 64, n_tlas = 8, n_disp = 64, disp_sz = 16;
	UINT frames = 40, warmup = 8, runs = 3;
	ID3D12Resource *vb_up = NULL, *inst_up = NULL, *out_buf = NULL;
	ID3D12Resource *rg = NULL, *ms = NULL, *hg = NULL;
	struct rt_as_buf *blases = NULL, tlas = { 0 };
	D3D12_RAYTRACING_GEOMETRY_DESC *geoms = NULL;
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS *in_b = NULL;
	D3D12_RESOURCE_BARRIER *bars = NULL;
	ID3D12RootSignature *grs = NULL;
	ID3D12StateObject *so = NULL;
	ID3D12StateObjectProperties *props = NULL;
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	unsigned char *vb_map = NULL;
	D3D12_RAYTRACING_INSTANCE_DESC *inst_map = NULL;
	UINT *px = NULL;
	int rc = 1;

	if (!c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0)) {
		printf("  FAIL: DXR not supported\n");
		return 1;
	}
	for (int i = 0; i < argc; i++) {
		if (!strcmp(argv[i], "--updates") && i + 1 < argc)
			n_upd = (UINT)strtoul(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--tlas-updates") && i + 1 < argc)
			n_tlas = (UINT)strtoul(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--dispatches") && i + 1 < argc)
			n_disp = (UINT)strtoul(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--disp-size") && i + 1 < argc)
			disp_sz = (UINT)strtoul(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--frames") && i + 1 < argc)
			frames = (UINT)strtoul(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--warmup") && i + 1 < argc)
			warmup = (UINT)strtoul(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--runs") && i + 1 < argc)
			runs = (UINT)strtoul(argv[++i], NULL, 10);
	}
	if (n_upd < 1) n_upd = 1;
	if (n_upd > 512) n_upd = 512;
	if (n_tlas < 1) n_tlas = 1;
	if (n_tlas > n_upd) n_tlas = n_upd;
	if (n_disp < 1) n_disp = 1;
	if (n_disp > 1024) n_disp = 1024;
	if (disp_sz < 4) disp_sz = 4;
	if (frames < 1) frames = 1;
	if (runs < 1) runs = 1;
	if (runs > BENCH2_MAX_RUNS) runs = BENCH2_MAX_RUNS;

	blases = (struct rt_as_buf *)calloc(n_upd, sizeof(*blases));
	geoms = (D3D12_RAYTRACING_GEOMETRY_DESC *)calloc(n_upd, sizeof(*geoms));
	in_b = (D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS *)calloc(n_upd, sizeof(*in_b));
	bars = (D3D12_RESOURCE_BARRIER *)calloc(n_upd, sizeof(*bars));
	px = (UINT *)calloc((size_t)disp_sz * disp_sz, sizeof(UINT));
	if (!blases || !geoms || !in_b || !bars || !px)
		goto out;

	if (rt_buf(c, &rt_upload_heap, (UINT64)n_upd * CPU_VB_STRIDE, D3D12_RESOURCE_FLAG_NONE,
		   D3D12_RESOURCE_STATE_GENERIC_READ, &vb_up) ||
	    rt_buf(c, &rt_upload_heap, (UINT64)n_upd * sizeof(D3D12_RAYTRACING_INSTANCE_DESC),
		   D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &inst_up) ||
	    rt_buf(c, &rt_default_heap, (UINT64)disp_sz * disp_sz * 4,
		   D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &out_buf))
		goto out;

	if (FAILED(ID3D12Resource_Map(vb_up, 0, NULL, (void **)&vb_map)) ||
	    FAILED(ID3D12Resource_Map(inst_up, 0, NULL, (void **)&inst_map)))
		goto out;
	memset(vb_map, 0, (size_t)n_upd * CPU_VB_STRIDE);
	memset(inst_map, 0, (size_t)n_upd * sizeof(*inst_map));

	D3D12_GPU_VIRTUAL_ADDRESS vb_base = ID3D12Resource_GetGPUVirtualAddress(vb_up);
	UINT side = (UINT)ceil(sqrt((double)n_upd));
	if (side < 1) side = 1;
	for (UINT i = 0; i < n_upd; i++) {
		memcpy(vb_map + (size_t)i * CPU_VB_STRIDE, g_cpu_quad, sizeof(g_cpu_quad));
		geoms[i].Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
		geoms[i].Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
		geoms[i].Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
		geoms[i].Triangles.VertexCount = 6;
		geoms[i].Triangles.VertexBuffer.StartAddress = vb_base + (UINT64)i * CPU_VB_STRIDE;
		geoms[i].Triangles.VertexBuffer.StrideInBytes = 12;

		in_b[i].Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
		in_b[i].Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE |
				D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
		in_b[i].NumDescs = 1;
		in_b[i].pGeometryDescs = &geoms[i];
		if (rt_bench_alloc_as(c, &in_b[i], &blases[i]))
			goto out;

		UINT gx = i % side, gy = i / side;
		rt_set_identity_3x4(inst_map[i].Transform);
		inst_map[i].Transform[0][3] = -0.80f + 1.60f * ((float)gx + 0.5f) / (float)side;
		inst_map[i].Transform[1][3] = -0.80f + 1.60f * ((float)gy + 0.5f) / (float)side;
		inst_map[i].Transform[2][3] = 0.5f;
		inst_map[i].InstanceID = i;
		inst_map[i].InstanceMask = 0xFF;
		inst_map[i].AccelerationStructure = ID3D12Resource_GetGPUVirtualAddress(blases[i].buf);
	}

	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in_t = { 0 };
	in_t.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
	in_t.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE |
		     D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
	in_t.NumDescs = n_upd;
	in_t.InstanceDescs = ID3D12Resource_GetGPUVirtualAddress(inst_up);
	if (rt_bench_alloc_as(c, &in_t, &tlas))
		goto out;

	if (rt_make_global_rs(c, &grs) || rt_build_basic_pso(c, grs, &so, &props))
		goto out;
	const WCHAR *rg_n[1] = { L"RayGenBasic" }, *ms_n[1] = { L"MissBasic" }, *hg_n[1] = { L"HitBasic" };
	if (rt_fill_sbt(c, props, rg_n, NULL, 0, 1, &rg) ||
	    rt_fill_sbt(c, props, ms_n, NULL, 0, 1, &ms) ||
	    rt_fill_sbt(c, props, hg_n, NULL, 0, 1, &hg) ||
	    rt_alloc_list(c, &alloc, &cl))
		goto out;

	/* Initial full build of all BLASes and TLAS */
	for (UINT i = 0; i < n_upd; i++) {
		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd = { 0 };
		bd.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(blases[i].buf);
		bd.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(blases[i].scratch);
		bd.Inputs = in_b[i];
		ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &bd, 0, NULL);
		bars[i].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
		bars[i].UAV.pResource = blases[i].buf;
	}
	ID3D12GraphicsCommandList4_ResourceBarrier(cl, n_upd, bars);
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC td0 = { 0 };
	td0.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(tlas.buf);
	td0.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(tlas.scratch);
	td0.Inputs = in_t;
	ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &td0, 0, NULL);
	rt_uav_barrier(cl, tlas.buf);
	if (rt_run_list(c, cl, "bench_cpu_init"))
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
	dr.Width = disp_sz; dr.Height = disp_sz; dr.Depth = 1;

	D3D12_GPU_VIRTUAL_ADDRESS tlas_va = ID3D12Resource_GetGPUVirtualAddress(tlas.buf);
	D3D12_GPU_VIRTUAL_ADDRESS out_va = ID3D12Resource_GetGPUVirtualAddress(out_buf);
	ID3D12CommandList *lists[1] = { (ID3D12CommandList *)cl };

	double r_rec[BENCH2_MAX_RUNS], r_sub[BENCH2_MAX_RUNS];
	double r_cpu[BENCH2_MAX_RUNS], r_wall[BENCH2_MAX_RUNS];

	for (UINT run = 0; run < runs; run++) {
		double sum_rec = 0.0, sum_sub = 0.0, sum_cpu = 0.0, sum_wall = 0.0;
		for (UINT fr = 0; fr < warmup + frames; fr++) {
			float dz = 0.002f * (float)(fr & 7u);
			for (UINT i = 0; i < n_upd; i++) {
				float *vp = (float *)(vb_map + (size_t)i * CPU_VB_STRIDE);
				vp[2] = dz;
				vp[11] = dz;
			}
			inst_map[0].Transform[2][3] = 0.5f + dz;

			double t0 = rt_now_ms();
			if (FAILED(ID3D12CommandAllocator_Reset(alloc)) ||
			    FAILED(ID3D12GraphicsCommandList4_Reset(cl, alloc, NULL)))
				goto out;

			ID3D12GraphicsCommandList4_SetPipelineState1(cl, so);
			ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, grs);
			ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 1, out_va);

			for (UINT ch = 0; ch < n_tlas; ch++) {
				UINT b0 = (ch * n_upd) / n_tlas;
				UINT b1 = ((ch + 1u) * n_upd) / n_tlas;
				UINT d0 = (ch * n_disp) / n_tlas;
				UINT d1 = ((ch + 1u) * n_disp) / n_tlas;

				for (UINT bi = b0; bi < b1; bi++) {
					D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC ud = { 0 };
					D3D12_GPU_VIRTUAL_ADDRESS bva = ID3D12Resource_GetGPUVirtualAddress(blases[bi].buf);
					ud.DestAccelerationStructureData = bva;
					ud.SourceAccelerationStructureData = bva;
					ud.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(blases[bi].scratch);
					ud.Inputs = in_b[bi];
					ud.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
					ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &ud, 0, NULL);
					bars[bi - b0].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
					bars[bi - b0].UAV.pResource = blases[bi].buf;
				}
				if (b1 > b0)
					ID3D12GraphicsCommandList4_ResourceBarrier(cl, b1 - b0, bars);

				D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC ut = { 0 };
				ut.DestAccelerationStructureData = tlas_va;
				ut.SourceAccelerationStructureData = tlas_va;
				ut.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(tlas.scratch);
				ut.Inputs = in_t;
				ut.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
				ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &ut, 0, NULL);
				rt_uav_barrier(cl, tlas.buf);

				ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 0, tlas_va);
				for (UINT di = d0; di < d1; di++) {
					UINT cb[4] = { disp_sz, disp_sz, 0xFF, di };
					ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 2, 4, cb, 0);
					ID3D12GraphicsCommandList4_DispatchRays(cl, &dr);
				}
				rt_uav_barrier(cl, out_buf);
			}
			if (FAILED(ID3D12GraphicsCommandList4_Close(cl)))
				goto out;
			double t1 = rt_now_ms();
			ID3D12CommandQueue_ExecuteCommandLists(c->queue, 1, lists);
			double t2 = rt_now_ms();

			if (FAILED(ID3D12CommandQueue_Signal(c->queue, c->fence, ++c->fence_value)) ||
			    rt_wait(c, c->fence_value, "bench_cpu_frame"))
				goto out;
			double t3 = rt_now_ms();

			if (fr >= warmup) {
				sum_rec += (t1 - t0);
				sum_sub += (t2 - t1);
				sum_cpu += (t2 - t0);
				sum_wall += (t3 - t0);
			}
		}
		r_rec[run] = sum_rec / (double)frames;
		r_sub[run] = sum_sub / (double)frames;
		r_cpu[run] = sum_cpu / (double)frames;
		r_wall[run] = sum_wall / (double)frames;
	}

	if (rt_readback(c, out_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
			(UINT64)disp_sz * disp_sz * 4, px))
		goto out;
	UINT hit_px = 0;
	for (UINT i = 0; i < disp_sz * disp_sz; i++) {
		UINT r = px[i] & 255u;
		if (r > 40) hit_px++;
	}

	double rec_m, rec_l, rec_h, sub_m, sub_l, sub_h;
	double cpu_m, cpu_l, cpu_h, wal_m, wal_l, wal_h;
	med_spread(r_rec, runs, &rec_m, &rec_l, &rec_h);
	med_spread(r_sub, runs, &sub_m, &sub_l, &sub_h);
	med_spread(r_cpu, runs, &cpu_m, &cpu_l, &cpu_h);
	med_spread(r_wall, runs, &wal_m, &wal_l, &wal_h);

	printf("  bench_cpu blas_upd=%u tlas_upd=%u dispatches=%u (%ux%u) frames=%u warmup=%u runs=%u:\n",
	       n_upd, n_tlas, n_disp, disp_sz, disp_sz, frames, warmup, runs);
	printf("    record_ms: %.3f (%.3f..%.3f)\n", rec_m, rec_l, rec_h);
	printf("    submit_ms: %.3f (%.3f..%.3f)\n", sub_m, sub_l, sub_h);
	printf("    cpu_ms:    %.3f (%.3f..%.3f)\n", cpu_m, cpu_l, cpu_h);
	printf("    wall_ms:   %.3f (%.3f..%.3f)\n", wal_m, wal_l, wal_h);
	printf("    verify:    hit_px=%u/%u\n", hit_px, disp_sz * disp_sz);
	fflush(stdout);

	char txt_path[MAX_PATH], csv_path[MAX_PATH];
	rt_out_path(c, "bench_cpu", "txt", txt_path, sizeof(txt_path));
	rt_out_path(c, "bench_cpu", "csv", csv_path, sizeof(csv_path));
	FILE *tf = fopen(txt_path, "w");
	if (tf) {
		rt_print_env(&c->env, tf);
		fprintf(tf,
			"blas_upd=%u tlas_upd=%u dispatches=%u disp_size=%ux%u frames=%u warmup=%u runs=%u\n"
			"record_ms=%.3f (%.3f..%.3f)\nsubmit_ms=%.3f (%.3f..%.3f)\n"
			"cpu_ms=%.3f (%.3f..%.3f)\nwall_ms=%.3f (%.3f..%.3f)\nhit_px=%u\n",
			n_upd, n_tlas, n_disp, disp_sz, disp_sz, frames, warmup, runs,
			rec_m, rec_l, rec_h, sub_m, sub_l, sub_h,
			cpu_m, cpu_l, cpu_h, wal_m, wal_l, wal_h, hit_px);
		fclose(tf);
	}
	FILE *cf = fopen(csv_path, "w");
	if (cf) {
		fprintf(cf,
			"arch,mode,blas_upd,tlas_upd,dispatches,disp_size,frames,runs,"
			"record_ms,record_spread,submit_ms,submit_spread,"
			"cpu_ms,cpu_spread,wall_ms,wall_spread,hit_px\n");
		fprintf(cf,
			"%s,%s,%u,%u,%u,%u,%u,%u,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%u\n",
			c->env.arch, c->env.mode, n_upd, n_tlas, n_disp, disp_sz, frames, runs,
			rec_m, rec_h - rec_l, sub_m, sub_h - sub_l,
			cpu_m, cpu_h - cpu_l, wal_m, wal_h - wal_l, hit_px);
		fclose(cf);
	}
	if (hit_px == 0) {
		printf("  FAIL: no triangle hits seen in output buffer\n");
		goto out;
	}
	rc = 0;
out:
	if (inst_up && inst_map) ID3D12Resource_Unmap(inst_up, 0, NULL);
	if (vb_up && vb_map) ID3D12Resource_Unmap(vb_up, 0, NULL);
	free(px); free(bars); free(in_b); free(geoms);
	if (blases) {
		for (UINT i = 0; i < n_upd; i++) rt_free_as(&blases[i]);
		free(blases);
	}
	rt_free_as(&tlas);
	RT_RELEASE(cl); RT_RELEASE(alloc);
	RT_RELEASE(hg); RT_RELEASE(ms); RT_RELEASE(rg);
	RT_RELEASE(props); RT_RELEASE(so); RT_RELEASE(grs);
	RT_RELEASE(out_buf); RT_RELEASE(inst_up); RT_RELEASE(vb_up);
	return rc;
}
