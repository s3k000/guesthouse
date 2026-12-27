// SPDX-License-Identifier: MIT
//
// Engine-style DXR correctness cases for d3d12rt (part 2):
//   - rt_stream_blas:  creating, compacting, and releasing 296 BLASes while rendering
//   - rt_tlas_rebuild: TLAS rebuilt from scratch every frame with changing instance counts

#include "d3d12rt.h"
#include "rt/rt_shaders.h"

/* =========================================================================
 * 1. rt_stream_blas: create, compact, render, and release 296 BLASes
 * ========================================================================= */
#define STREAM_SLOTS   32u
#define STREAM_FRAMES  12u
#define STREAM_PER_FR  24u

int case_rt_stream_blas(struct rt_ctx *c)
{
	const UINT w = 128, h = 128;
	ID3D12Resource *slot_blas[STREAM_SLOTS];
	ID3D12Resource *vb_up = NULL, *inst_up = NULL, *post_buf = NULL, *post_rb = NULL;
	ID3D12Resource *out_buf = NULL, *rg = NULL, *ms = NULL, *hg = NULL;
	ID3D12Resource *scratch = NULL;
	struct rt_as_buf tlas = { 0 };
	ID3D12RootSignature *grs = NULL;
	ID3D12StateObject *so = NULL;
	ID3D12StateObjectProperties *props = NULL;
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	UINT *px = (UINT *)calloc((size_t)w * h, sizeof(UINT));
	UINT64 total_raw = 0, total_comp = 0;
	UINT created = 0, released = 0;
	int rc = 1;

	memset(slot_blas, 0, sizeof(slot_blas));
	if (!px || !c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0)) {
		printf("  FAIL: DXR not supported\n");
		goto out;
	}
	if (rt_make_global_rs(c, &grs) || rt_build_basic_pso(c, grs, &so, &props))
		goto out;
	const WCHAR *rg_n[1] = { L"RayGenBasic" }, *ms_n[1] = { L"MissBasic" }, *hg_n[1] = { L"HitBasic" };
	if (rt_fill_sbt(c, props, rg_n, NULL, 0, 1, &rg) ||
	    rt_fill_sbt(c, props, ms_n, NULL, 0, 1, &ms) ||
	    rt_fill_sbt(c, props, hg_n, NULL, 0, 1, &hg) ||
	    rt_buf(c, &rt_upload_heap, STREAM_SLOTS * 256, D3D12_RESOURCE_FLAG_NONE,
		   D3D12_RESOURCE_STATE_GENERIC_READ, &vb_up) ||
	    rt_buf(c, &rt_upload_heap, STREAM_SLOTS * sizeof(D3D12_RAYTRACING_INSTANCE_DESC),
		   D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &inst_up) ||
	    rt_buf(c, &rt_default_heap, STREAM_SLOTS * 16, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &post_buf) ||
	    rt_buf(c, &rt_readback_heap, STREAM_SLOTS * 16, D3D12_RESOURCE_FLAG_NONE,
		   D3D12_RESOURCE_STATE_COPY_DEST, &post_rb) ||
	    rt_buf(c, &rt_default_heap, (UINT64)w * h * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &out_buf) ||
	    rt_alloc_list(c, &alloc, &cl))
		goto out;
	ID3D12GraphicsCommandList4_Close(cl);

	D3D12_RAYTRACING_GEOMETRY_DESC g0;
	memset(&g0, 0, sizeof(g0));
	g0.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
	g0.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
	g0.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
	g0.Triangles.VertexCount = 6;
	g0.Triangles.VertexBuffer.StartAddress = ID3D12Resource_GetGPUVirtualAddress(vb_up);
	g0.Triangles.VertexBuffer.StrideInBytes = 12;

	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in_b = { 0 }, in_t = { 0 };
	in_b.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	in_b.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION |
		     D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
	in_b.NumDescs = 1; in_b.pGeometryDescs = &g0;
	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO bpi = { 0 };
	ID3D12Device5_GetRaytracingAccelerationStructurePrebuildInfo(c->dev5, &in_b, &bpi);
	UINT64 blas_sz = RT_ALIGN(bpi.ResultDataMaxSizeInBytes, 256);
	UINT64 scr_sz = RT_ALIGN(bpi.ScratchDataSizeInBytes, 256);
	if (rt_buf(c, &rt_default_heap, scr_sz * STREAM_SLOTS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_COMMON, &scratch))
		goto out;

	in_t.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
	in_t.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
	in_t.NumDescs = STREAM_SLOTS;
	in_t.InstanceDescs = ID3D12Resource_GetGPUVirtualAddress(inst_up);
	if (rt_bench_alloc_as(c, &in_t, &tlas))
		goto out;

	UINT cursor = 0;
	for (UINT fr = 0; fr < STREAM_FRAMES; fr++) {
		UINT batch = (fr == 0) ? STREAM_SLOTS : STREAM_PER_FR;
		ID3D12Resource *raw_blases[STREAM_SLOTS];
		memset(raw_blases, 0, sizeof(raw_blases));

		unsigned char *vmap = NULL;
		ID3D12Resource_Map(vb_up, 0, NULL, (void **)&vmap);
		for (UINT k = 0; k < batch; k++) {
			float tilt = 0.04f * (float)((fr + k) & 7u);
			float q[18] = {
				0.0f, 0.0f, tilt,   1.0f, 0.0f, 0.0f,  1.0f, 1.0f, -tilt,
				0.0f, 0.0f, tilt,   1.0f, 1.0f, -tilt, 0.0f, 1.0f, 0.0f,
			};
			memcpy(vmap + (size_t)k * 256, q, sizeof(q));
		}
		ID3D12Resource_Unmap(vb_up, 0, NULL);

		ID3D12CommandAllocator_Reset(alloc);
		ID3D12GraphicsCommandList4_Reset(cl, alloc, NULL);
		D3D12_GPU_VIRTUAL_ADDRESS vb_base = ID3D12Resource_GetGPUVirtualAddress(vb_up);
		D3D12_GPU_VIRTUAL_ADDRESS scr_base = ID3D12Resource_GetGPUVirtualAddress(scratch);
		D3D12_GPU_VIRTUAL_ADDRESS post_va = ID3D12Resource_GetGPUVirtualAddress(post_buf);

		for (UINT k = 0; k < batch; k++) {
			if (rt_buf(c, &rt_default_heap, blas_sz, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
				   D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, &raw_blases[k])) {
				for (UINT j = 0; j < k; j++) RT_RELEASE(raw_blases[j]);
				goto out;
			}
			D3D12_RAYTRACING_GEOMETRY_DESC gk = g0;
			gk.Triangles.VertexBuffer.StartAddress = vb_base + (UINT64)k * 256;
			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd = { 0 };
			bd.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(raw_blases[k]);
			bd.ScratchAccelerationStructureData = scr_base + (UINT64)k * scr_sz;
			bd.Inputs = in_b;
			bd.Inputs.pGeometryDescs = &gk;
			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC pbi = {
				post_va + (UINT64)k * 16,
				D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE
			};
			ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &bd, 1, &pbi);
			rt_uav_barrier(cl, raw_blases[k]);
			total_raw += blas_sz;
		}
		rt_transition(cl, post_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
		ID3D12GraphicsCommandList4_CopyBufferRegion(cl, post_rb, 0, post_buf, 0, (UINT64)batch * 16);
		rt_transition(cl, post_buf, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		if (rt_run_list(c, cl, "stream_build_blas")) {
			for (UINT j = 0; j < batch; j++) RT_RELEASE(raw_blases[j]);
			goto out;
		}

		UINT64 *csizes = NULL;
		ID3D12Resource_Map(post_rb, 0, NULL, (void **)&csizes);
		ID3D12Resource *retired[STREAM_SLOTS];
		memset(retired, 0, sizeof(retired));

		ID3D12CommandAllocator_Reset(alloc);
		ID3D12GraphicsCommandList4_Reset(cl, alloc, NULL);
		for (UINT k = 0; k < batch; k++) {
			UINT64 csz = RT_ALIGN(csizes[k * 2] ? csizes[k * 2] : blas_sz, 256);
			ID3D12Resource *cblas = NULL;
			if (rt_buf(c, &rt_default_heap, csz, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
				   D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, &cblas)) {
				ID3D12Resource_Unmap(post_rb, 0, NULL);
				for (UINT j = 0; j < batch; j++) RT_RELEASE(raw_blases[j]);
				goto out;
			}
			ID3D12GraphicsCommandList4_CopyRaytracingAccelerationStructure(
				cl,
				ID3D12Resource_GetGPUVirtualAddress(cblas),
				ID3D12Resource_GetGPUVirtualAddress(raw_blases[k]),
				D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT);
			rt_uav_barrier(cl, cblas);
			total_comp += csz;
			created++;

			UINT slot = cursor++ % STREAM_SLOTS;
			if (slot_blas[slot]) {
				retired[k] = slot_blas[slot];
				released++;
			}
			slot_blas[slot] = cblas;
		}
		ID3D12Resource_Unmap(post_rb, 0, NULL);

		D3D12_RAYTRACING_INSTANCE_DESC *imap = NULL;
		ID3D12Resource_Map(inst_up, 0, NULL, (void **)&imap);
		memset(imap, 0, STREAM_SLOTS * sizeof(*imap));
		for (UINT i = 0; i < STREAM_SLOTS; i++) {
			UINT gx = i % 8u, gy = i / 8u;
			rt_set_identity_3x4(imap[i].Transform);
			imap[i].Transform[0][0] = 0.21f;
			imap[i].Transform[1][1] = 0.40f;
			imap[i].Transform[0][3] = -0.94f + (float)gx * 0.24f;
			imap[i].Transform[1][3] = 0.90f - (float)(gy + 1) * 0.45f;
			imap[i].Transform[2][3] = 0.5f;
			imap[i].InstanceID = i;
			imap[i].InstanceMask = 0xFF;
			imap[i].AccelerationStructure = ID3D12Resource_GetGPUVirtualAddress(slot_blas[i]);
		}
		ID3D12Resource_Unmap(inst_up, 0, NULL);

		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC td = { 0 };
		td.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(tlas.buf);
		td.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(tlas.scratch);
		td.Inputs = in_t;
		ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(cl, &td, 0, NULL);
		rt_uav_barrier(cl, tlas.buf);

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
		dr.HitGroupTable.StartAddress = ID3D12Resource_GetGPUVirtualAddress(hg);
		dr.HitGroupTable.SizeInBytes = RT_SBT_STRIDE;
		dr.HitGroupTable.StrideInBytes = RT_SBT_STRIDE;
		dr.Width = w; dr.Height = h; dr.Depth = 1;
		ID3D12GraphicsCommandList4_DispatchRays(cl, &dr);
		rt_uav_barrier(cl, out_buf);
		int err = rt_run_list(c, cl, "stream_compact_render");

		for (UINT k = 0; k < batch; k++) {
			RT_RELEASE(raw_blases[k]);
			RT_RELEASE(retired[k]);
		}
		if (err)
			goto out;
	}

	if (rt_readback(c, out_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, (UINT64)w * h * 4, px))
		goto out;
	UINT hit_px = 0;
	for (UINT i = 0; i < w * h; i++)
		if ((px[i] & 255u) > 35u) hit_px++;

	char sum[160];
	snprintf(sum, sizeof(sum), "frames=%u blas_created=%u blas_released=%u raw_kb=%llu comp_kb=%llu hit_px=%u",
		 STREAM_FRAMES, created, released,
		 (unsigned long long)(total_raw >> 10), (unsigned long long)(total_comp >> 10), hit_px);
	rt_eng_save_out(c, "rt_stream_blas", w, h, px, sum);
	printf("  rt_stream_blas: %s\n", sum);
	if (hit_px < 4000) {
		printf("  FAIL: too few hit pixels after BLAS streaming (%u)\n", hit_px);
		goto out;
	}
	rc = 0;
out:
	free(px);
	for (UINT i = 0; i < STREAM_SLOTS; i++) RT_RELEASE(slot_blas[i]);
	rt_free_as(&tlas);
	RT_RELEASE(cl); RT_RELEASE(alloc); RT_RELEASE(scratch);
	RT_RELEASE(out_buf); RT_RELEASE(post_rb); RT_RELEASE(post_buf);
	RT_RELEASE(inst_up); RT_RELEASE(vb_up);
	RT_RELEASE(hg); RT_RELEASE(ms); RT_RELEASE(rg);
	RT_RELEASE(props); RT_RELEASE(so); RT_RELEASE(grs);
	return rc;
}

/* =========================================================================
 * 2. rt_tlas_rebuild: TLAS rebuilt from scratch every frame, changing counts
 * ========================================================================= */
int case_rt_tlas_rebuild(struct rt_ctx *c)
{
	const UINT qsz = 64, out_w = 128, out_h = 128;
	static const UINT counts[10] = { 1, 16, 64, 4, 128, 32, 256, 8, 96, 48 };
	ID3D12Resource *vb = NULL, *out_buf = NULL, *rg = NULL, *ms = NULL, *hg = NULL;
	struct rt_as_buf blas = { 0 };
	ID3D12RootSignature *grs = NULL;
	ID3D12StateObject *so = NULL;
	ID3D12StateObjectProperties *props = NULL;
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	UINT *qpx = (UINT *)calloc((size_t)qsz * qsz, sizeof(UINT));
	UINT *comp = (UINT *)calloc((size_t)out_w * out_h, sizeof(UINT));
	int rc = 1;

	if (!qpx || !comp || !c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0)) {
		printf("  FAIL: DXR not supported\n");
		goto out;
	}
	if (rt_build_blas_tri(c, rt_eng_quad, 6, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb, &blas) ||
	    rt_make_global_rs(c, &grs))
		goto out;

	D3D12_EXPORT_DESC exps[3] = {
		{ L"ManyInstRG", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"ManyInstMiss", NULL, D3D12_EXPORT_FLAG_NONE },
		{ L"ManyInstCH", NULL, D3D12_EXPORT_FLAG_NONE },
	};
	D3D12_DXIL_LIBRARY_DESC lib = { { rt_lib_stress, sizeof(rt_lib_stress) }, 3, exps };
	D3D12_HIT_GROUP_DESC hgd = { L"HitTlasReb", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"ManyInstCH", NULL };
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
	const WCHAR *rg_n[1] = { L"ManyInstRG" }, *ms_n[1] = { L"ManyInstMiss" }, *hg_n[1] = { L"HitTlasReb" };
	if (rt_fill_sbt(c, props, rg_n, NULL, 0, 1, &rg) ||
	    rt_fill_sbt(c, props, ms_n, NULL, 0, 1, &ms) ||
	    rt_fill_sbt(c, props, hg_n, NULL, 0, 1, &hg) ||
	    rt_buf(c, &rt_default_heap, (UINT64)qsz * qsz * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &out_buf) ||
	    rt_alloc_list(c, &alloc, &cl))
		goto out;
	ID3D12GraphicsCommandList4_Close(cl);

	D3D12_GPU_VIRTUAL_ADDRESS bva = ID3D12Resource_GetGPUVirtualAddress(blas.buf);
	UINT max_seen_uniq = 0;
	for (UINT fr = 0; fr < 10; fr++) {
		UINT cnt = counts[fr];
		UINT side = (UINT)ceil(sqrt((double)cnt));
		float cell = 1.92f / (float)side;
		D3D12_RAYTRACING_INSTANCE_DESC *insts =
			(D3D12_RAYTRACING_INSTANCE_DESC *)calloc(cnt, sizeof(*insts));
		ID3D12Resource *ibuf = NULL;
		struct rt_as_buf tlas = { 0 };
		if (!insts) goto out;

		for (UINT i = 0; i < cnt; i++) {
			UINT gx = i % side, gy = i / side;
			rt_set_identity_3x4(insts[i].Transform);
			insts[i].Transform[0][0] = cell * 0.84f;
			insts[i].Transform[1][1] = cell * 0.84f;
			insts[i].Transform[0][3] = -0.96f + (float)gx * cell + cell * 0.08f;
			insts[i].Transform[1][3] = 0.96f - (float)(gy + 1) * cell + cell * 0.08f;
			insts[i].Transform[2][3] = 0.5f;
			insts[i].InstanceID = (i * 5u + fr * 7u) & 1023u;
			insts[i].InstanceMask = 0xFF;
			insts[i].AccelerationStructure = bva;
		}
		int err = rt_build_tlas_n(c, insts, cnt,
					  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD,
					  &ibuf, &tlas);
		free(insts);
		if (err) { RT_RELEASE(ibuf); rt_free_as(&tlas); goto out; }

		ID3D12CommandAllocator_Reset(alloc);
		ID3D12GraphicsCommandList4_Reset(cl, alloc, NULL);
		ID3D12GraphicsCommandList4_SetPipelineState1(cl, so);
		ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, grs);
		ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 0, ID3D12Resource_GetGPUVirtualAddress(tlas.buf));
		ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(out_buf));
		UINT cb[4] = { qsz, qsz, 0xFF, fr };
		ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 2, 4, cb, 0);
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
		dr.Width = qsz; dr.Height = qsz; dr.Depth = 1;
		ID3D12GraphicsCommandList4_DispatchRays(cl, &dr);
		rt_uav_barrier(cl, out_buf);
		err = rt_run_list(c, cl, "rt_tlas_rebuild") ||
		      rt_readback(c, out_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, (UINT64)qsz * qsz * 4, qpx);
		RT_RELEASE(ibuf);
		rt_free_as(&tlas);
		if (err) goto out;

		UINT u = rt_eng_count_uniq(qpx, qsz * qsz);
		if (u > max_seen_uniq) max_seen_uniq = u;
		int q = (fr == 3) ? 0 : (fr == 1 ? 1 : (fr == 2 ? 2 : (fr == 9 ? 3 : -1)));
		if (q >= 0) {
			UINT ox = (q & 1) ? qsz : 0, oy = (q & 2) ? qsz : 0;
			for (UINT y = 0; y < qsz; y++)
				memcpy(comp + (size_t)(oy + y) * out_w + ox, qpx + (size_t)y * qsz, qsz * sizeof(UINT));
		}
	}

	char sum[128];
	snprintf(sum, sizeof(sum), "frames=10 counts=1..256 max_frame_unique=%u comp_unique=%u",
		 max_seen_uniq, rt_eng_count_uniq(comp, out_w * out_h));
	rt_eng_save_out(c, "rt_tlas_rebuild", out_w, out_h, comp, sum);
	printf("  rt_tlas_rebuild: %s\n", sum);
	if (max_seen_uniq < 120) {
		printf("  FAIL: expected >=120 distinct colors on 256-instance rebuild, got %u\n", max_seen_uniq);
		goto out;
	}
	rc = 0;
out:
	free(comp); free(qpx);
	RT_RELEASE(cl); RT_RELEASE(alloc); RT_RELEASE(out_buf);
	RT_RELEASE(hg); RT_RELEASE(ms); RT_RELEASE(rg);
	RT_RELEASE(props); RT_RELEASE(so); RT_RELEASE(grs);
	RT_RELEASE(vb);
	rt_free_as(&blas);
	return rc;
}
