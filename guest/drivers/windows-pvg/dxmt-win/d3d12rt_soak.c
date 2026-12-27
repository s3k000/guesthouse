// SPDX-License-Identifier: MIT
//
// Long-running engine-workload DXR soak test (d3d12rt soak):
//   Continuously runs deferred hybrid rendering (raster G-buffer + inline PS RayQuery +
//   RT shadows + RT reflections + RT AO + bilateral denoiser CS) alongside per-frame
//   BLAS creation/compaction/release streaming, full TLAS rebuilds with changing counts,
//   per-frame SBT rewrites, a 500,000-entry shader-visible SRV descriptor heap, and
//   periodic AddToStateObject + release cycles, logging frame time drift, process memory,
//   handle count, and guest commit memory every 5 seconds.

#include "d3d12rt.h"
#include "rt/rt_shaders.h"
#include <psapi.h>

#define SOAK_EXTRA_SLOTS 32u

static int cmp_dbl_soak(const void *a, const void *b)
{
	double da = *(const double *)a, db = *(const double *)b;
	return (da > db) - (da < db);
}

static void read_mem_stats(double *priv_mb, double *ws_mb, DWORD *handles,
			   double *commit_mb, double *limit_mb, double *free_phys_mb)
{
	PROCESS_MEMORY_COUNTERS_EX pmc;
	memset(&pmc, 0, sizeof(pmc));
	pmc.cb = sizeof(pmc);
	if (GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pmc, sizeof(pmc))) {
		*priv_mb = (double)pmc.PrivateUsage / (1024.0 * 1024.0);
		*ws_mb = (double)pmc.WorkingSetSize / (1024.0 * 1024.0);
	}
	GetProcessHandleCount(GetCurrentProcess(), handles);

	PERFORMANCE_INFORMATION pi;
	memset(&pi, 0, sizeof(pi));
	pi.cb = sizeof(pi);
	if (GetPerformanceInfo(&pi, sizeof(pi))) {
		double ps_mb = (double)pi.PageSize / (1024.0 * 1024.0);
		*commit_mb = (double)pi.CommitTotal * ps_mb;
		*limit_mb = (double)pi.CommitLimit * ps_mb;
		*free_phys_mb = (double)pi.PhysicalAvailable * ps_mb;
	}
}

int case_soak(struct rt_ctx *c, int argc, char **argv)
{
	double duration_s = 600.0;
	UINT w = 512, h = 288, stream_per_fr = 4, add_period = 200;
	struct rt_hybrid_state st;
	ID3D12Device7 *dev7 = NULL;
	ID3D12Resource *extra_blas[SOAK_EXTRA_SLOTS];
	ID3D12Resource *ex_vb = NULL, *ex_scr = NULL, *ex_post = NULL, *ex_post_rb = NULL;
	ID3D12Resource *dyn_inst = NULL;
	struct rt_as_buf dyn_tlas = { 0 };
	ID3D12CommandAllocator *s_alloc = NULL;
	ID3D12GraphicsCommandList4 *s_cl = NULL;
	ID3D12RootSignature *add_grs = NULL;
	ID3D12StateObject *add_col = NULL;
	FILE *csv_f = NULL;
	double *win_ms = (double *)malloc(8192 * sizeof(double));
	int rc = 1;

	memset(&st, 0, sizeof(st));
	memset(extra_blas, 0, sizeof(extra_blas));
	if (!win_ms || !c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_1)) {
		printf("  FAIL: DXR 1.1 required for soak\n");
		free(win_ms);
		return 1;
	}
	for (int i = 0; i < argc; i++) {
		if (!strcmp(argv[i], "--seconds") && i + 1 < argc)
			duration_s = strtod(argv[++i], NULL);
		else if (!strcmp(argv[i], "--res") && i + 1 < argc)
			sscanf(argv[++i], "%ux%u", &w, &h);
		else if (!strcmp(argv[i], "--stream") && i + 1 < argc)
			stream_per_fr = (UINT)strtoul(argv[++i], NULL, 10);
	}
	if (duration_s < 5.0) duration_s = 5.0;
	if (stream_per_fr > 16) stream_per_fr = 16;

	if (rt_hybrid_init(c, w, h, 1, 500000u, &st))
		goto out;
	ID3D12Device_QueryInterface(c->dev, &IID_ID3D12Device7, (void **)&dev7);

	if (rt_buf(c, &rt_upload_heap, SOAK_EXTRA_SLOTS * 256, D3D12_RESOURCE_FLAG_NONE,
		   D3D12_RESOURCE_STATE_GENERIC_READ, &ex_vb) ||
	    rt_buf(c, &rt_upload_heap, (5 + SOAK_EXTRA_SLOTS) * sizeof(D3D12_RAYTRACING_INSTANCE_DESC),
		   D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &dyn_inst) ||
	    rt_buf(c, &rt_default_heap, SOAK_EXTRA_SLOTS * 16, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &ex_post) ||
	    rt_buf(c, &rt_readback_heap, SOAK_EXTRA_SLOTS * 16, D3D12_RESOURCE_FLAG_NONE,
		   D3D12_RESOURCE_STATE_COPY_DEST, &ex_post_rb) ||
	    rt_alloc_list(c, &s_alloc, &s_cl))
		goto out;
	ID3D12GraphicsCommandList4_Close(s_cl);

	D3D12_RAYTRACING_GEOMETRY_DESC eg;
	memset(&eg, 0, sizeof(eg));
	eg.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
	eg.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
	eg.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
	eg.Triangles.VertexCount = 6;
	eg.Triangles.VertexBuffer.StartAddress = ID3D12Resource_GetGPUVirtualAddress(ex_vb);
	eg.Triangles.VertexBuffer.StrideInBytes = 12;

	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in_eb = { 0 }, in_dt = { 0 };
	in_eb.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	in_eb.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION |
		      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
	in_eb.NumDescs = 1; in_eb.pGeometryDescs = &eg;
	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO epi = { 0 };
	ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(c->dev5, &in_eb, &epi);
	UINT64 eb_sz = RT_ALIGN(epi.ResultDataMaxSizeInBytes, 256);
	UINT64 es_sz = RT_ALIGN(epi.ScratchDataSizeInBytes, 256);
	if (rt_buf(c, &rt_default_heap, es_sz * SOAK_EXTRA_SLOTS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_COMMON, &ex_scr))
		goto out;

	in_dt.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
	in_dt.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
	in_dt.NumDescs = 5u + SOAK_EXTRA_SLOTS;
	in_dt.InstanceDescs = ID3D12Resource_GetGPUVirtualAddress(dyn_inst);
	if (rt_bench_alloc_as(c, &in_dt, &dyn_tlas))
		goto out;

	if (dev7 && rt_make_global_rs(c, &add_grs) == 0) {
		D3D12_EXPORT_DESC ec_exp = { L"SoakColCH", L"ClosestHitBasic", D3D12_EXPORT_FLAG_NONE };
		D3D12_DXIL_LIBRARY_DESC ec_lib = { { rt_lib_basic, sizeof(rt_lib_basic) }, 1, &ec_exp };
		D3D12_HIT_GROUP_DESC ec_hg = { L"SoakColHG", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"SoakColCH", NULL };
		D3D12_RAYTRACING_SHADER_CONFIG sc = { 16, 8 };
		D3D12_RAYTRACING_PIPELINE_CONFIG pc = { 1 };
		D3D12_GLOBAL_ROOT_SIGNATURE gsub = { add_grs };
		D3D12_STATE_SUBOBJECT csubs[5] = {
			{ D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &ec_lib },
			{ D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &ec_hg },
			{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &sc },
			{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pc },
			{ D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &gsub },
		};
		D3D12_STATE_OBJECT_DESC cdesc = { D3D12_STATE_OBJECT_TYPE_COLLECTION, 5, csubs };
		ID3D12Device5_CreateStateObject(c->dev5, &cdesc, &IID_ID3D12StateObject, (void **)&add_col);
	}

	char csv_path[MAX_PATH];
	rt_out_path(c, "soak", "csv", csv_path, sizeof(csv_path));
	csv_f = fopen(csv_path, "w");
	if (csv_f)
		fprintf(csv_f,
			"elapsed_s,frames,fps_win,p50_ms,p95_ms,max_ms,"
			"proc_priv_mb,proc_ws_mb,handles,guest_commit_mb,guest_limit_mb,guest_free_phys_mb,"
			"blases_streamed,add_so_cycles\n");

	printf("  soak start: res=%ux%u duration=%.0fs stream=%u/frame heap=500000\n",
	       w, h, duration_s, stream_per_fr);
	fflush(stdout);

	double t_start = rt_now_ms(), t_last_log = t_start;
	UINT frames = 0, win_n = 0, cursor = 0, blases_streamed = 0, add_cycles = 0;

	for (;;) {
		double t_f0 = rt_now_ms();
		double el_s = (t_f0 - t_start) / 1000.0;
		if (el_s >= duration_s)
			break;

		UINT batch = (frames == 0) ? SOAK_EXTRA_SLOTS : stream_per_fr;
		ID3D12Resource *raw_b[SOAK_EXTRA_SLOTS], *ret_b[SOAK_EXTRA_SLOTS];
		memset(raw_b, 0, sizeof(raw_b));
		memset(ret_b, 0, sizeof(ret_b));

		unsigned char *vmap = NULL;
		ID3D12Resource_Map(ex_vb, 0, NULL, (void **)&vmap);
		for (UINT k = 0; k < batch; k++) {
			float s = 0.08f;
			float z = 0.01f * (float)((frames + k) & 7u);
			float q[18] = { -s,-s,z, s,-s,z, s,s,z, -s,-s,z, s,s,z, -s,s,z };
			memcpy(vmap + (size_t)k * 256, q, sizeof(q));
		}
		ID3D12Resource_Unmap(ex_vb, 0, NULL);

		ID3D12CommandAllocator_Reset(s_alloc);
		ID3D12GraphicsCommandList4_Reset(s_cl, s_alloc, NULL);
		D3D12_GPU_VIRTUAL_ADDRESS vb_va = ID3D12Resource_GetGPUVirtualAddress(ex_vb);
		D3D12_GPU_VIRTUAL_ADDRESS sc_va = ID3D12Resource_GetGPUVirtualAddress(ex_scr);
		D3D12_GPU_VIRTUAL_ADDRESS po_va = ID3D12Resource_GetGPUVirtualAddress(ex_post);
		for (UINT k = 0; k < batch; k++) {
			if (rt_buf(c, &rt_default_heap, eb_sz, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
				   D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, &raw_b[k])) {
				for (UINT j = 0; j < k; j++) RT_RELEASE(raw_b[j]);
				goto out;
			}
			D3D12_RAYTRACING_GEOMETRY_DESC gk = eg;
			gk.Triangles.VertexBuffer.StartAddress = vb_va + (UINT64)k * 256;
			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd = { 0 };
			bd.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(raw_b[k]);
			bd.ScratchAccelerationStructureData = sc_va + (UINT64)k * es_sz;
			bd.Inputs = in_eb; bd.Inputs.pGeometryDescs = &gk;
			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC pbi = {
				po_va + (UINT64)k * 16,
				D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE
			};
			ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(s_cl, &bd, 1, &pbi);
			rt_uav_barrier(s_cl, raw_b[k]);
		}
		rt_transition(s_cl, ex_post, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
		ID3D12GraphicsCommandList4_CopyBufferRegion(s_cl, ex_post_rb, 0, ex_post, 0, (UINT64)batch * 16);
		rt_transition(s_cl, ex_post, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		if (rt_run_list(c, s_cl, "soak_blas_build")) {
			for (UINT j = 0; j < batch; j++) RT_RELEASE(raw_b[j]);
			goto out;
		}

		UINT64 *csz = NULL;
		ID3D12Resource_Map(ex_post_rb, 0, NULL, (void **)&csz);
		ID3D12CommandAllocator_Reset(s_alloc);
		ID3D12GraphicsCommandList4_Reset(s_cl, s_alloc, NULL);
		for (UINT k = 0; k < batch; k++) {
			UINT64 sz = RT_ALIGN(csz[k * 2] ? csz[k * 2] : eb_sz, 256);
			ID3D12Resource *cb = NULL;
			if (rt_buf(c, &rt_default_heap, sz, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
				   D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, &cb)) {
				ID3D12Resource_Unmap(ex_post_rb, 0, NULL);
				for (UINT j = 0; j < batch; j++) RT_RELEASE(raw_b[j]);
				goto out;
			}
			ID3D12GraphicsCommandList4_CopyRaytracingAccelerationStructure(
				s_cl, ID3D12Resource_GetGPUVirtualAddress(cb),
				ID3D12Resource_GetGPUVirtualAddress(raw_b[k]),
				D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT);
			rt_uav_barrier(s_cl, cb);
			UINT slot = cursor++ % SOAK_EXTRA_SLOTS;
			ret_b[k] = extra_blas[slot];
			extra_blas[slot] = cb;
			blases_streamed++;
		}
		ID3D12Resource_Unmap(ex_post_rb, 0, NULL);

		UINT n_extra = 8u + ((frames * 5u) % (SOAK_EXTRA_SLOTS - 7u));
		D3D12_RAYTRACING_INSTANCE_DESC *imap = NULL;
		ID3D12Resource_Map(dyn_inst, 0, NULL, (void **)&imap);
		memset(imap, 0, (5u + n_extra) * sizeof(*imap));
		for (UINT i = 0; i < 5; i++) {
			rt_set_identity_3x4(imap[i].Transform);
			imap[i].InstanceID = i;
			imap[i].InstanceMask = 0xFF;
			imap[i].AccelerationStructure = ID3D12Resource_GetGPUVirtualAddress(st.blas[i].buf);
		}
		for (UINT i = 0; i < n_extra; i++) {
			rt_set_identity_3x4(imap[5 + i].Transform);
			imap[5 + i].Transform[0][3] = -1.4f + 2.8f * (float)(i % 8u) / 7.0f;
			imap[5 + i].Transform[1][3] = 0.55f + 0.25f * (float)(i / 8u);
			imap[5 + i].Transform[2][3] = 1.45f;
			imap[5 + i].InstanceID = 5u + i;
			imap[5 + i].InstanceMask = 0xFF;
			imap[5 + i].AccelerationStructure = ID3D12Resource_GetGPUVirtualAddress(extra_blas[i]);
		}
		ID3D12Resource_Unmap(dyn_inst, 0, NULL);

		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC td = { 0 };
		td.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(dyn_tlas.buf);
		td.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(dyn_tlas.scratch);
		td.Inputs = in_dt;
		td.Inputs.NumDescs = 5u + n_extra;
		ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(s_cl, &td, 0, NULL);
		rt_uav_barrier(s_cl, dyn_tlas.buf);
		int berr = rt_run_list(c, s_cl, "soak_compact_tlas");
		for (UINT k = 0; k < batch; k++) {
			RT_RELEASE(raw_b[k]);
			RT_RELEASE(ret_b[k]);
		}
		if (berr) goto out;

		unsigned char *sm = NULL;
		if (SUCCEEDED(ID3D12Resource_Map(st.hg_sbt, 0, NULL, (void **)&sm))) {
			void *id = ID3D12StateObjectProperties_GetShaderIdentifier(st.rt_props, L"HitHybridRefl");
			if (id) memcpy(sm, id, 32);
			ID3D12Resource_Unmap(st.hg_sbt, 0, NULL);
		}

		if (rt_hybrid_run_frame(&st, frames, ID3D12Resource_GetGPUVirtualAddress(dyn_tlas.buf), "soak_hybrid"))
			goto out;

		if (dev7 && add_col && (frames % add_period) == 0) {
			D3D12_EXPORT_DESC be[2] = {
				{ L"RayGenBasic", NULL, D3D12_EXPORT_FLAG_NONE },
				{ L"MissBasic", NULL, D3D12_EXPORT_FLAG_NONE },
			};
			D3D12_DXIL_LIBRARY_DESC bl = { { rt_lib_basic, sizeof(rt_lib_basic) }, 2, be };
			D3D12_RAYTRACING_SHADER_CONFIG sc = { 16, 8 };
			D3D12_RAYTRACING_PIPELINE_CONFIG pc = { 1 };
			D3D12_GLOBAL_ROOT_SIGNATURE gsub = { add_grs };
			D3D12_STATE_OBJECT_CONFIG soc = { D3D12_STATE_OBJECT_FLAG_ALLOW_STATE_OBJECT_ADDITIONS };
			D3D12_STATE_SUBOBJECT bs[5] = {
				{ D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &bl },
				{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &sc },
				{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pc },
				{ D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &gsub },
				{ D3D12_STATE_SUBOBJECT_TYPE_STATE_OBJECT_CONFIG, &soc },
			};
			D3D12_STATE_OBJECT_DESC bd = { D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, 5, bs };
			ID3D12StateObject *s0 = NULL, *s1 = NULL;
			if (SUCCEEDED(ID3D12Device5_CreateStateObject(c->dev5, &bd, &IID_ID3D12StateObject, (void **)&s0))) {
				D3D12_EXISTING_COLLECTION_DESC ec = { add_col, 0, NULL };
				D3D12_STATE_SUBOBJECT as[2] = {
					{ D3D12_STATE_SUBOBJECT_TYPE_STATE_OBJECT_CONFIG, &soc },
					{ D3D12_STATE_SUBOBJECT_TYPE_EXISTING_COLLECTION, &ec },
				};
				D3D12_STATE_OBJECT_DESC ad = { D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, 2, as };
				if (SUCCEEDED(ID3D12Device7_AddToStateObject(dev7, &ad, s0, &IID_ID3D12StateObject, (void **)&s1)))
					add_cycles++;
			}
			RT_RELEASE(s1); RT_RELEASE(s0);
		}

		double t_f1 = rt_now_ms();
		if (win_n < 8192) win_ms[win_n++] = t_f1 - t_f0;
		frames++;

		if ((t_f1 - t_last_log) >= 5000.0) {
			double w_s = (t_f1 - t_last_log) / 1000.0;
			qsort(win_ms, win_n, sizeof(double), cmp_dbl_soak);
			double p50 = win_n ? win_ms[win_n / 2] : 0.0;
			double p95 = win_n ? win_ms[(win_n * 95u) / 100u] : 0.0;
			double mx = win_n ? win_ms[win_n - 1] : 0.0;
			double fps = w_s > 0.0 ? (double)win_n / w_s : 0.0;
			double priv_mb = 0, ws_mb = 0, com_mb = 0, lim_mb = 0, fph_mb = 0;
			DWORD handles = 0;
			read_mem_stats(&priv_mb, &ws_mb, &handles, &com_mb, &lim_mb, &fph_mb);
			double cur_el = (t_f1 - t_start) / 1000.0;

			printf("  [t=%5.1fs] fr=%5u fps=%5.1f p50=%5.2f p95=%5.2f max=%5.2f ms | "
			       "proc=%.1f/%.1fMB hnd=%lu | commit=%.0f/%.0fMB physFree=%.0fMB | blas=%u add=%u\n",
			       cur_el, frames, fps, p50, p95, mx, priv_mb, ws_mb, (unsigned long)handles,
			       com_mb, lim_mb, fph_mb, blases_streamed, add_cycles);
			fflush(stdout);
			if (csv_f) {
				fprintf(csv_f, "%.1f,%u,%.2f,%.3f,%.3f,%.3f,%.1f,%.1f,%lu,%.1f,%.1f,%.1f,%u,%u\n",
					cur_el, frames, fps, p50, p95, mx, priv_mb, ws_mb, (unsigned long)handles,
					com_mb, lim_mb, fph_mb, blases_streamed, add_cycles);
				fflush(csv_f);
			}
			win_n = 0;
			t_last_log = t_f1;

			if (lim_mb > 0.0 && (lim_mb - com_mb) < 1024.0) {
				printf("  FAIL: COMMIT_GUARD triggered (commit=%.0f/%.0f MB)\n", com_mb, lim_mb);
				goto out;
			}
		}
	}

	double priv_mb = 0, ws_mb = 0, com_mb = 0, lim_mb = 0, fph_mb = 0;
	DWORD handles = 0;
	read_mem_stats(&priv_mb, &ws_mb, &handles, &com_mb, &lim_mb, &fph_mb);
	printf("  soak DONE: elapsed=%.1fs frames=%u blases_streamed=%u add_so_cycles=%u "
	       "proc=%.1f/%.1fMB hnd=%lu commit=%.0f/%.0fMB\n",
	       (rt_now_ms() - t_start) / 1000.0, frames, blases_streamed, add_cycles,
	       priv_mb, ws_mb, (unsigned long)handles, com_mb, lim_mb);
	rc = 0;
out:
	if (csv_f) fclose(csv_f);
	free(win_ms);
	RT_RELEASE(add_col); RT_RELEASE(add_grs); RT_RELEASE(dev7);
	RT_RELEASE(s_cl); RT_RELEASE(s_alloc);
	rt_free_as(&dyn_tlas);
	RT_RELEASE(dyn_inst); RT_RELEASE(ex_post_rb); RT_RELEASE(ex_post);
	RT_RELEASE(ex_scr); RT_RELEASE(ex_vb);
	for (UINT i = 0; i < SOAK_EXTRA_SLOTS; i++) RT_RELEASE(extra_blas[i]);
	rt_hybrid_free(&st);
	return rc;
}
