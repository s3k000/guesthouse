// SPDX-License-Identifier: MIT
//
// Inline RayQuery (DXR 1.1 / SM 6.5) test cases for d3d12rt:
//   - rq_cs:       64x64 1-triangle CS inline RayQuery, root SRV + root UAV
//   - rq_cs_table: 64x64 1-triangle CS inline RayQuery, descriptor-table SRV + RWTexture2D UAV
//   - rq_ps:       64x64 1-triangle PS inline RayQuery, root SRV + RTV0

#include "d3d12rt.h"
#include "rt/rt_shaders.h"

static const float g_unit_tri[9] = {
	 0.0f,  0.65f, 0.0f,
	 0.65f, -0.55f, 0.0f,
	-0.65f, -0.55f, 0.0f,
};

static void count_rq_hits_misses(const UINT *px, UINT n, UINT *hits_out, UINT *misses_out)
{
	UINT hits = 0, misses = 0, i;

	for (i = 0; i < n; i++) {
		UINT r = px[i] & 0xFFu, g = (px[i] >> 8) & 0xFFu, b = (px[i] >> 16) & 0xFFu;
		if (abs((int)r - 26) <= 4 && abs((int)g - 38) <= 4 && abs((int)b - 64) <= 4)
			misses++;
		else
			hits++;
	}
	*hits_out = hits;
	*misses_out = misses;
}

int rt_run_rq_root(struct rt_ctx *c, D3D12_GPU_VIRTUAL_ADDRESS tlas_va, UINT w, UINT h, UINT mask, UINT mode,
		   UINT *pixels_out)
{
	D3D12_ROOT_PARAMETER params[3];
	D3D12_COMPUTE_PIPELINE_STATE_DESC pd;
	ID3D12RootSignature *rs = NULL;
	ID3D12PipelineState *pso = NULL;
	ID3D12Resource *out_buf = NULL;
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	UINT consts[4] = { w, h, mask, mode };
	int rc = 1;

	memset(params, 0, sizeof(params));
	params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
	params[0].Descriptor.ShaderRegister = 0;
	params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
	params[1].Descriptor.ShaderRegister = 0;
	params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	params[2].Constants.ShaderRegister = 0;
	params[2].Constants.Num32BitValues = 4;

	if (rt_make_rs(c, params, 3, D3D12_ROOT_SIGNATURE_FLAG_NONE, &rs))
		goto out;
	memset(&pd, 0, sizeof(pd));
	pd.pRootSignature = rs;
	pd.CS.pShaderBytecode = rt_cs_rq_root;
	pd.CS.BytecodeLength = sizeof(rt_cs_rq_root);
	if (FAILED(ID3D12Device_CreateComputePipelineState(c->dev, &pd, &IID_ID3D12PipelineState, (void **)&pso))) {
		printf("  FAIL: CreateComputePipelineState(cs_rq_root) failed\n");
		goto out;
	}
	if (rt_buf(c, &rt_default_heap, (UINT64)w * h * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &out_buf))
		goto out;
	if (rt_alloc_list(c, &alloc, &cl))
		goto out;

	ID3D12GraphicsCommandList4_SetPipelineState(cl, pso);
	ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
	ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(cl, 0, tlas_va);
	ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(cl, 1, ID3D12Resource_GetGPUVirtualAddress(out_buf));
	ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 2, 4, consts, 0);
	ID3D12GraphicsCommandList4_Dispatch(cl, (w + 7) / 8, (h + 7) / 8, 1);
	rt_uav_barrier(cl, out_buf);
	if (rt_run_list(c, cl, "cs_rq_root"))
		goto out;

	if (rt_readback(c, out_buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, (UINT64)w * h * 4, pixels_out))
		goto out;
	rc = 0;
out:
	RT_RELEASE(cl);
	RT_RELEASE(alloc);
	RT_RELEASE(out_buf);
	RT_RELEASE(pso);
	RT_RELEASE(rs);
	return rc;
}

static int save_rq_result(struct rt_ctx *c, const char *name, const UINT *px, UINT w, UINT h)
{
	UINT hits = 0, misses = 0;
	char path[MAX_PATH];
	FILE *f;

	count_rq_hits_misses(px, w * h, &hits, &misses);
	rt_out_path(c, name, "ppm", path, sizeof(path));
	rt_write_ppm(path, w, h, px);
	rt_out_path(c, name, "txt", path, sizeof(path));
	f = fopen(path, "w");
	if (f) {
		rt_print_env(&c->env, f);
		fprintf(f, "width=%u\nheight=%u\nhits=%u\nmisses=%u\n", w, h, hits, misses);
		UINT cp = px[(h / 2) * w + (w / 2)];
		fprintf(f, "center_rgba=%u,%u,%u,%u\n", cp & 255u, (cp >> 8) & 255u, (cp >> 16) & 255u, (cp >> 24) & 255u);
		fprintf(f, "result=%s\n", (hits > 100 && misses > 100) ? "PASS" : "FAIL");
		fclose(f);
	}
	printf("  %s: %ux%u hits=%u misses=%u\n", name, w, h, hits, misses);
	return (hits > 100 && misses > 100) ? 0 : 1;
}

int case_rq_cs(struct rt_ctx *c)
{
	UINT w = c->width, h = c->height;
	UINT *px = NULL;
	struct rt_as_buf blas = { 0 }, tlas = { 0 };
	ID3D12Resource *vb = NULL, *inst_buf = NULL;
	int rc = 1;

	if (!c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_1)) {
		printf("  FAIL: RayQuery requires DXR 1.1 (tier=%s)\n", rt_tier_name(c->env.rt_tier));
		return 1;
	}
	px = (UINT *)calloc((size_t)w * h, sizeof(UINT));
	if (!px)
		return 1;
	if (rt_build_blas_tri(c, g_unit_tri, 3, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb, &blas))
		goto out;
	if (rt_build_tlas_1(c, ID3D12Resource_GetGPUVirtualAddress(blas.buf), 0, 0xFF, 0,
			    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &inst_buf, &tlas))
		goto out;
	if (rt_run_rq_root(c, ID3D12Resource_GetGPUVirtualAddress(tlas.buf), w, h, 0xFF, 0, px))
		goto out;
	rc = save_rq_result(c, "rq_cs", px, w, h);
out:
	RT_RELEASE(inst_buf);
	RT_RELEASE(vb);
	rt_free_as(&tlas);
	rt_free_as(&blas);
	free(px);
	return rc;
}

static int readback_tex2d(struct rt_ctx *c, ID3D12Resource *tex, D3D12_RESOURCE_STATES state,
			  UINT w, UINT h, UINT *pixels_out)
{
	UINT pitch = (UINT)RT_ALIGN((UINT64)w * 4, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
	ID3D12Resource *rb = NULL;
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	D3D12_TEXTURE_COPY_LOCATION src, dst;
	unsigned char *mapped = NULL;
	int rc = 1;

	if (rt_buf(c, &rt_readback_heap, (UINT64)pitch * h, D3D12_RESOURCE_FLAG_NONE,
		   D3D12_RESOURCE_STATE_COPY_DEST, &rb))
		goto out;
	if (rt_alloc_list(c, &alloc, &cl))
		goto out;
	rt_transition(cl, tex, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
	memset(&src, 0, sizeof(src));
	src.pResource = tex;
	src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	memset(&dst, 0, sizeof(dst));
	dst.pResource = rb;
	dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	dst.PlacedFootprint.Footprint.Width = w;
	dst.PlacedFootprint.Footprint.Height = h;
	dst.PlacedFootprint.Footprint.Depth = 1;
	dst.PlacedFootprint.Footprint.RowPitch = pitch;
	ID3D12GraphicsCommandList4_CopyTextureRegion(cl, &dst, 0, 0, 0, &src, NULL);
	rt_transition(cl, tex, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
	if (rt_run_list(c, cl, "readback_tex2d"))
		goto out;

	if (FAILED(ID3D12Resource_Map(rb, 0, NULL, (void **)&mapped)))
		goto out;
	for (UINT y = 0; y < h; y++)
		memcpy(pixels_out + y * w, mapped + y * pitch, (size_t)w * 4);
	ID3D12Resource_Unmap(rb, 0, NULL);
	rc = 0;
out:
	RT_RELEASE(cl);
	RT_RELEASE(alloc);
	RT_RELEASE(rb);
	return rc;
}

int case_rq_cs_table(struct rt_ctx *c)
{
	UINT w = c->width, h = c->height;
	UINT *px = NULL;
	struct rt_as_buf blas = { 0 }, tlas = { 0 };
	ID3D12Resource *vb = NULL, *inst_buf = NULL, *tex = NULL;
	ID3D12DescriptorHeap *heap = NULL;
	ID3D12RootSignature *rs = NULL;
	ID3D12PipelineState *pso = NULL;
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	int rc = 1;

	if (!c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_1)) {
		printf("  FAIL: RayQuery requires DXR 1.1\n");
		return 1;
	}
	px = (UINT *)calloc((size_t)w * h, sizeof(UINT));
	if (!px)
		return 1;
	if (rt_build_blas_tri(c, g_unit_tri, 3, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb, &blas))
		goto out;
	if (rt_build_tlas_1(c, ID3D12Resource_GetGPUVirtualAddress(blas.buf), 0, 0xFF, 0,
			    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &inst_buf, &tlas))
		goto out;

	D3D12_RESOURCE_DESC td;
	memset(&td, 0, sizeof(td));
	td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	td.Width = w;
	td.Height = h;
	td.DepthOrArraySize = 1;
	td.MipLevels = 1;
	td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	td.SampleDesc.Count = 1;
	td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
	if (FAILED(ID3D12Device_CreateCommittedResource(c->dev, &rt_default_heap, D3D12_HEAP_FLAG_NONE, &td,
							D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL,
							&IID_ID3D12Resource, (void **)&tex)))
		goto out;

	D3D12_DESCRIPTOR_HEAP_DESC hd = { D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2,
					  D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0 };
	if (FAILED(ID3D12Device_CreateDescriptorHeap(c->dev, &hd, &IID_ID3D12DescriptorHeap, (void **)&heap)))
		goto out;

	UINT inc = ID3D12Device_GetDescriptorHandleIncrementSize(c->dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	D3D12_CPU_DESCRIPTOR_HANDLE cpu0 = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(heap);
	D3D12_CPU_DESCRIPTOR_HANDLE cpu1 = { cpu0.ptr + inc };
	D3D12_GPU_DESCRIPTOR_HANDLE gpu0 = ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(heap);
	D3D12_GPU_DESCRIPTOR_HANDLE gpu1 = { gpu0.ptr + inc };

	D3D12_SHADER_RESOURCE_VIEW_DESC srvd;
	memset(&srvd, 0, sizeof(srvd));
	srvd.Format = DXGI_FORMAT_UNKNOWN;
	srvd.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
	srvd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
	srvd.RaytracingAccelerationStructure.Location = ID3D12Resource_GetGPUVirtualAddress(tlas.buf);
	ID3D12Device_CreateShaderResourceView(c->dev, NULL, &srvd, cpu0);

	D3D12_UNORDERED_ACCESS_VIEW_DESC uavd;
	memset(&uavd, 0, sizeof(uavd));
	uavd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	uavd.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
	ID3D12Device_CreateUnorderedAccessView(c->dev, tex, NULL, &uavd, cpu1);

	D3D12_DESCRIPTOR_RANGE r_srv = { D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0 };
	D3D12_DESCRIPTOR_RANGE r_uav = { D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0 };
	D3D12_ROOT_PARAMETER params[3];
	memset(params, 0, sizeof(params));
	params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	params[0].DescriptorTable.NumDescriptorRanges = 1;
	params[0].DescriptorTable.pDescriptorRanges = &r_srv;
	params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
	params[1].DescriptorTable.NumDescriptorRanges = 1;
	params[1].DescriptorTable.pDescriptorRanges = &r_uav;
	params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	params[2].Constants.ShaderRegister = 0;
	params[2].Constants.Num32BitValues = 4;

	if (rt_make_rs(c, params, 3, D3D12_ROOT_SIGNATURE_FLAG_NONE, &rs))
		goto out;
	D3D12_COMPUTE_PIPELINE_STATE_DESC pd;
	memset(&pd, 0, sizeof(pd));
	pd.pRootSignature = rs;
	pd.CS.pShaderBytecode = rt_cs_rq_table;
	pd.CS.BytecodeLength = sizeof(rt_cs_rq_table);
	if (FAILED(ID3D12Device_CreateComputePipelineState(c->dev, &pd, &IID_ID3D12PipelineState, (void **)&pso))) {
		printf("  FAIL: CreateComputePipelineState(cs_rq_table) failed\n");
		goto out;
	}
	if (rt_alloc_list(c, &alloc, &cl))
		goto out;

	UINT consts[4] = { w, h, 0xFF, 0 };
	ID3D12GraphicsCommandList4_SetDescriptorHeaps(cl, 1, &heap);
	ID3D12GraphicsCommandList4_SetPipelineState(cl, pso);
	ID3D12GraphicsCommandList4_SetComputeRootSignature(cl, rs);
	ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 0, gpu0);
	ID3D12GraphicsCommandList4_SetComputeRootDescriptorTable(cl, 1, gpu1);
	ID3D12GraphicsCommandList4_SetComputeRoot32BitConstants(cl, 2, 4, consts, 0);
	ID3D12GraphicsCommandList4_Dispatch(cl, (w + 7) / 8, (h + 7) / 8, 1);
	rt_uav_barrier(cl, tex);
	if (rt_run_list(c, cl, "cs_rq_table"))
		goto out;
	if (readback_tex2d(c, tex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, w, h, px))
		goto out;
	rc = save_rq_result(c, "rq_cs_table", px, w, h);
out:
	RT_RELEASE(cl);
	RT_RELEASE(alloc);
	RT_RELEASE(pso);
	RT_RELEASE(rs);
	RT_RELEASE(heap);
	RT_RELEASE(tex);
	RT_RELEASE(inst_buf);
	RT_RELEASE(vb);
	rt_free_as(&tlas);
	rt_free_as(&blas);
	free(px);
	return rc;
}

int case_rq_ps(struct rt_ctx *c)
{
	UINT w = c->width, h = c->height;
	UINT *px = NULL;
	struct rt_as_buf blas = { 0 }, tlas = { 0 };
	ID3D12Resource *vb = NULL, *inst_buf = NULL, *rt = NULL;
	ID3D12DescriptorHeap *rtv_heap = NULL;
	ID3D12RootSignature *rs = NULL;
	ID3D12PipelineState *pso = NULL;
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	int rc = 1;

	if (!c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_1)) {
		printf("  FAIL: RayQuery PS requires DXR 1.1\n");
		return 1;
	}
	px = (UINT *)calloc((size_t)w * h, sizeof(UINT));
	if (!px)
		return 1;
	if (rt_build_blas_tri(c, g_unit_tri, 3, D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE,
			      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &vb, &blas))
		goto out;
	if (rt_build_tlas_1(c, ID3D12Resource_GetGPUVirtualAddress(blas.buf), 0, 0xFF, 0,
			    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE, &inst_buf, &tlas))
		goto out;

	D3D12_DESCRIPTOR_HEAP_DESC hd = { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, 0, 0 };
	if (FAILED(ID3D12Device_CreateDescriptorHeap(c->dev, &hd, &IID_ID3D12DescriptorHeap, (void **)&rtv_heap)))
		goto out;
	D3D12_RESOURCE_DESC rd;
	memset(&rd, 0, sizeof(rd));
	rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	rd.Width = w;
	rd.Height = h;
	rd.DepthOrArraySize = 1;
	rd.MipLevels = 1;
	rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	rd.SampleDesc.Count = 1;
	rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
	if (FAILED(ID3D12Device_CreateCommittedResource(c->dev, &rt_default_heap, D3D12_HEAP_FLAG_NONE, &rd,
							D3D12_RESOURCE_STATE_RENDER_TARGET, NULL,
							&IID_ID3D12Resource, (void **)&rt)))
		goto out;
	D3D12_CPU_DESCRIPTOR_HANDLE rtv = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(rtv_heap);
	ID3D12Device_CreateRenderTargetView(c->dev, rt, NULL, rtv);

	D3D12_ROOT_PARAMETER params[2];
	memset(params, 0, sizeof(params));
	params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
	params[0].Descriptor.ShaderRegister = 0;
	params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	params[1].Constants.ShaderRegister = 0;
	params[1].Constants.Num32BitValues = 4;
	params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	if (rt_make_rs(c, params, 2, D3D12_ROOT_SIGNATURE_FLAG_NONE, &rs))
		goto out;

	D3D12_GRAPHICS_PIPELINE_STATE_DESC pd;
	memset(&pd, 0, sizeof(pd));
	pd.pRootSignature = rs;
	pd.VS.pShaderBytecode = rt_vs_rq_fs;
	pd.VS.BytecodeLength = sizeof(rt_vs_rq_fs);
	pd.PS.pShaderBytecode = rt_ps_rq_root;
	pd.PS.BytecodeLength = sizeof(rt_ps_rq_root);
	pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	pd.SampleMask = UINT_MAX;
	pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	pd.NumRenderTargets = 1;
	pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	pd.SampleDesc.Count = 1;
	if (FAILED(ID3D12Device_CreateGraphicsPipelineState(c->dev, &pd, &IID_ID3D12PipelineState, (void **)&pso))) {
		printf("  FAIL: CreateGraphicsPipelineState(ps_rq_root) failed\n");
		goto out;
	}
	if (rt_alloc_list(c, &alloc, &cl))
		goto out;

	D3D12_VIEWPORT vp = { 0, 0, (float)w, (float)h, 0, 1 };
	D3D12_RECT sc = { 0, 0, (LONG)w, (LONG)h };
	const float clr[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	UINT consts[4] = { w, h, 0xFF, 0 };

	ID3D12GraphicsCommandList4_SetPipelineState(cl, pso);
	ID3D12GraphicsCommandList4_SetGraphicsRootSignature(cl, rs);
	ID3D12GraphicsCommandList4_SetGraphicsRootShaderResourceView(cl, 0, ID3D12Resource_GetGPUVirtualAddress(tlas.buf));
	ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(cl, 1, 4, consts, 0);
	ID3D12GraphicsCommandList4_RSSetViewports(cl, 1, &vp);
	ID3D12GraphicsCommandList4_RSSetScissorRects(cl, 1, &sc);
	ID3D12GraphicsCommandList4_OMSetRenderTargets(cl, 1, &rtv, FALSE, NULL);
	ID3D12GraphicsCommandList4_ClearRenderTargetView(cl, rtv, clr, 0, NULL);
	ID3D12GraphicsCommandList4_IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ID3D12GraphicsCommandList4_DrawInstanced(cl, 3, 1, 0, 0);
	if (rt_run_list(c, cl, "ps_rq_root"))
		goto out;
	if (readback_tex2d(c, rt, D3D12_RESOURCE_STATE_RENDER_TARGET, w, h, px))
		goto out;
	rc = save_rq_result(c, "rq_ps", px, w, h);
out:
	RT_RELEASE(cl);
	RT_RELEASE(alloc);
	RT_RELEASE(pso);
	RT_RELEASE(rs);
	RT_RELEASE(rt);
	RT_RELEASE(rtv_heap);
	RT_RELEASE(inst_buf);
	RT_RELEASE(vb);
	rt_free_as(&tlas);
	rt_free_as(&blas);
	free(px);
	return rc;
}
