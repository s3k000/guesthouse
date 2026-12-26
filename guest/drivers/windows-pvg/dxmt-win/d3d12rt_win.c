// SPDX-License-Identifier: MIT
//
// Windowed DXR benchmark (d3d12rt window):
//   Renders the animated Cornell + torus + dynamic sphere bench scene into a
//   real Win32 window via a DXGI_SWAP_EFFECT_FLIP_DISCARD swap chain, performs
//   one swap-chain + G-buffer resize to the target resolution (1280x720 or
//   1920x1080), runs N seconds with Present, saves one presented back-buffer
//   frame as PPM, reports FPS, frame time median / p95 / p99, and GPU time per
//   phase, and exits cleanly.

#include "d3d12rt.h"
#include "rt/rt_shaders.h"

#define WIN_BUF_COUNT 2u
#define WIN_MAX_SAMPLES 32768u

static LRESULT CALLBACK rt_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	return DefWindowProcW(hwnd, msg, wp, lp);
}

static void pump_messages(void)
{
	MSG msg;
	while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}
}

static int cmp_dbl(const void *a, const void *b)
{
	double da = *(const double *)a, db = *(const double *)b;
	return (da > db) - (da < db);
}

static double percentile(const double *sorted, UINT n, int pct)
{
	if (n == 0)
		return 0.0;
	UINT idx = (UINT)(((UINT64)(n - 1) * (UINT64)pct) / 100u);
	return sorted[idx];
}

struct win_state {
	struct rt_ctx *c;
	HWND hwnd;
	DWORD style;
	IDXGIFactory4 *fac;
	IDXGISwapChain1 *sc1;
	IDXGISwapChain3 *sc3;
	bool tearing_supported;
	bool tearing_used;
	UINT display_hz;
	ID3D12DescriptorHeap *rtv_heap;
	UINT rtv_inc;
	ID3D12Resource *bb[WIN_BUF_COUNT];
	D3D12_CPU_DESCRIPTOR_HANDLE rtv[WIN_BUF_COUNT];

	UINT w, h, static_tris, total_tris;
	struct rt_bench_mesh smesh, dmesh;
	ID3D12Resource *svb, *sib, *dvb, *dib, *inst_buf;
	ID3D12Resource *hit_pos, *hit_nm, *accum, *cb_buf;
	ID3D12Resource *q_rb;
	ID3D12QueryHeap *qheap;
	struct rt_as_buf sblas, dblas, tlas;
	D3D12_RAYTRACING_GEOMETRY_DESC g_stat, g_dyn;
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in_s, in_d, in_t;

	ID3D12RootSignature *rt_rs, *tone_rs;
	ID3D12StateObject *so;
	ID3D12StateObjectProperties *props;
	ID3D12PipelineState *tone_pso;
	ID3D12Resource *rg0, *rg1, *rg2, *ms, *hg;
	ID3D12CommandAllocator *alloc;
	ID3D12GraphicsCommandList4 *cl;
};

static void win_release_size_deps(struct win_state *st)
{
	for (UINT i = 0; i < WIN_BUF_COUNT; i++)
		RT_RELEASE(st->bb[i]);
	RT_RELEASE(st->hit_pos);
	RT_RELEASE(st->hit_nm);
	RT_RELEASE(st->accum);
}

static int win_acquire_size_deps(struct win_state *st, UINT w, UINT h)
{
	D3D12_CPU_DESCRIPTOR_HANDLE base =
		ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(st->rtv_heap);
	UINT64 gbytes = (UINT64)w * h * 16;

	st->w = w;
	st->h = h;
	for (UINT i = 0; i < WIN_BUF_COUNT; i++) {
		RT_CHECK("SwapChain::GetBuffer",
			 IDXGISwapChain3_GetBuffer(st->sc3, i, &IID_ID3D12Resource, (void **)&st->bb[i]));
		st->rtv[i].ptr = base.ptr + (SIZE_T)i * st->rtv_inc;
		ID3D12Device_CreateRenderTargetView(st->c->dev, st->bb[i], NULL, st->rtv[i]);
	}
	if (rt_buf(st->c, &rt_default_heap, gbytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &st->hit_pos) ||
	    rt_buf(st->c, &rt_default_heap, gbytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &st->hit_nm) ||
	    rt_buf(st->c, &rt_default_heap, gbytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
		   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, &st->accum))
		return 1;
	return 0;
}

static int win_resize(struct win_state *st, UINT new_w, UINT new_h)
{
	/* Ensure all prior GPU frames referencing back buffers have retired */
	RT_CHECK("Signal(pre-resize)",
		 ID3D12CommandQueue_Signal(st->c->queue, st->c->fence, ++st->c->fence_value));
	if (rt_wait(st->c, st->c->fence_value, "window_pre_resize"))
		return 1;
	win_release_size_deps(st);

	RECT rc = { 0, 0, (LONG)new_w, (LONG)new_h };
	AdjustWindowRect(&rc, st->style, FALSE);
	int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
	int ww = rc.right - rc.left, wh = rc.bottom - rc.top;
	int px = (ww < sw) ? 24 : 0, py = (wh < sh) ? 24 : 0;
	SetWindowPos(st->hwnd, HWND_TOP, px, py, ww, wh, SWP_SHOWWINDOW);
	pump_messages();

	UINT sc_flags = st->tearing_used ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;
	RT_CHECK("ResizeBuffers",
		 IDXGISwapChain3_ResizeBuffers(st->sc3, WIN_BUF_COUNT, new_w, new_h,
						DXGI_FORMAT_R8G8B8A8_UNORM, sc_flags));
	return win_acquire_size_deps(st, new_w, new_h);
}

static int win_make_tonemap_pso(struct win_state *st)
{
	D3D12_ROOT_PARAMETER p[2];
	memset(p, 0, sizeof(p));
	p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
	p[0].Descriptor.ShaderRegister = 0;
	p[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
	p[1].Constants.ShaderRegister = 0;
	p[1].Constants.Num32BitValues = 4;
	p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
	if (rt_make_rs(st->c, p, 2, D3D12_ROOT_SIGNATURE_FLAG_NONE, &st->tone_rs))
		return 1;

	D3D12_GRAPHICS_PIPELINE_STATE_DESC gd;
	memset(&gd, 0, sizeof(gd));
	gd.pRootSignature = st->tone_rs;
	gd.VS.pShaderBytecode = rt_vs_rq_fs;
	gd.VS.BytecodeLength = sizeof(rt_vs_rq_fs);
	gd.PS.pShaderBytecode = rt_ps_tonemap;
	gd.PS.BytecodeLength = sizeof(rt_ps_tonemap);
	gd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
	gd.SampleMask = UINT_MAX;
	gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
	gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
	gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
	gd.NumRenderTargets = 1;
	gd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
	gd.SampleDesc.Count = 1;
	RT_CHECK("CreateGraphicsPipelineState(tonemap)",
		 ID3D12Device_CreateGraphicsPipelineState(st->c->dev, &gd,
							  &IID_ID3D12PipelineState,
							  (void **)&st->tone_pso));
	return 0;
}

static void win_free(struct win_state *st)
{
	if (st->c && st->c->queue && st->c->fence) {
		ID3D12CommandQueue_Signal(st->c->queue, st->c->fence, ++st->c->fence_value);
		rt_wait(st->c, st->c->fence_value, "window_shutdown");
	}
	win_release_size_deps(st);
	RT_RELEASE(st->cl); RT_RELEASE(st->alloc);
	RT_RELEASE(st->hg); RT_RELEASE(st->ms);
	RT_RELEASE(st->rg2); RT_RELEASE(st->rg1); RT_RELEASE(st->rg0);
	RT_RELEASE(st->tone_pso); RT_RELEASE(st->tone_rs);
	RT_RELEASE(st->props); RT_RELEASE(st->so); RT_RELEASE(st->rt_rs);
	RT_RELEASE(st->q_rb); RT_RELEASE(st->qheap);
	RT_RELEASE(st->cb_buf); RT_RELEASE(st->inst_buf);
	RT_RELEASE(st->dib); RT_RELEASE(st->dvb); RT_RELEASE(st->sib); RT_RELEASE(st->svb);
	rt_free_as(&st->tlas); rt_free_as(&st->dblas); rt_free_as(&st->sblas);
	rt_bench_mesh_free(&st->dmesh); rt_bench_mesh_free(&st->smesh);
	RT_RELEASE(st->rtv_heap);
	RT_RELEASE(st->sc3); RT_RELEASE(st->sc1); RT_RELEASE(st->fac);
	if (st->hwnd) {
		DestroyWindow(st->hwnd);
		st->hwnd = NULL;
	}
}

static int win_init(struct rt_ctx *c, UINT target_tris, UINT init_w, UINT init_h,
		    UINT target_w, UINT target_h, UINT sync_interval, bool want_tearing,
		    struct win_state *st)
{
	WNDCLASSW wc;
	DEVMODEW dm;
	memset(st, 0, sizeof(*st));
	st->c = c;

	memset(&dm, 0, sizeof(dm));
	dm.dmSize = sizeof(dm);
	if (EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &dm))
		st->display_hz = dm.dmDisplayFrequency;

	memset(&wc, 0, sizeof(wc));
	wc.lpfnWndProc = rt_wndproc;
	wc.hInstance = GetModuleHandleW(NULL);
	wc.lpszClassName = L"d3d12rtWindowClass";
	RegisterClassW(&wc);

	int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
	st->style = ((int)target_w >= sw || (int)target_h >= sh)
		    ? (WS_POPUP | WS_VISIBLE) : (WS_OVERLAPPEDWINDOW | WS_VISIBLE);
	RECT rc = { 0, 0, (LONG)init_w, (LONG)init_h };
	AdjustWindowRect(&rc, st->style, FALSE);
	st->hwnd = CreateWindowExW(0, wc.lpszClassName, L"d3d12rt window", st->style,
				   24, 24, rc.right - rc.left, rc.bottom - rc.top,
				   NULL, NULL, wc.hInstance, NULL);
	if (!st->hwnd) {
		printf("  FAIL: CreateWindowExW failed: %lu\n", GetLastError());
		return 1;
	}
	ShowWindow(st->hwnd, SW_SHOW);
	SetForegroundWindow(st->hwnd);
	pump_messages();

	RT_CHECK("CreateDXGIFactory4", rt_create_factory(&IID_IDXGIFactory4, (void **)&st->fac));
	IDXGIFactory4_MakeWindowAssociation(st->fac, st->hwnd, DXGI_MWA_NO_ALT_ENTER);

	BOOL allow_tearing = FALSE;
	IDXGIFactory5 *fac5 = NULL;
	if (SUCCEEDED(IDXGIFactory4_QueryInterface(st->fac, &IID_IDXGIFactory5, (void **)&fac5))) {
		if (FAILED(IDXGIFactory5_CheckFeatureSupport(fac5, DXGI_FEATURE_PRESENT_ALLOW_TEARING,
							     &allow_tearing, sizeof(allow_tearing))))
			allow_tearing = FALSE;
		IDXGIFactory5_Release(fac5);
	}
	st->tearing_supported = allow_tearing != FALSE;
	st->tearing_used = (sync_interval == 0) && want_tearing && st->tearing_supported;

	DXGI_SWAP_CHAIN_DESC1 sd;
	memset(&sd, 0, sizeof(sd));
	sd.Width = init_w;
	sd.Height = init_h;
	sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	sd.SampleDesc.Count = 1;
	sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	sd.BufferCount = WIN_BUF_COUNT;
	sd.Scaling = DXGI_SCALING_STRETCH;
	sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	sd.Flags = st->tearing_used ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;
	HRESULT hr_sc = IDXGIFactory4_CreateSwapChainForHwnd(st->fac, (IUnknown *)c->queue, st->hwnd,
							     &sd, NULL, NULL, &st->sc1);
	if (FAILED(hr_sc) && st->tearing_used) {
		printf("  NOTE: CreateSwapChainForHwnd(ALLOW_TEARING) failed 0x%08lx, retrying without tearing\n",
		       (unsigned long)hr_sc);
		st->tearing_used = false;
		sd.Flags = 0;
		hr_sc = IDXGIFactory4_CreateSwapChainForHwnd(st->fac, (IUnknown *)c->queue, st->hwnd,
							     &sd, NULL, NULL, &st->sc1);
	}
	RT_CHECK("CreateSwapChainForHwnd", hr_sc);
	RT_CHECK("QI SwapChain3",
		 IDXGISwapChain1_QueryInterface(st->sc1, &IID_IDXGISwapChain3, (void **)&st->sc3));

	D3D12_DESCRIPTOR_HEAP_DESC rtv_hd = { D3D12_DESCRIPTOR_HEAP_TYPE_RTV, WIN_BUF_COUNT, 0, 0 };
	RT_CHECK("CreateRTVHeap",
		 ID3D12Device_CreateDescriptorHeap(c->dev, &rtv_hd,
						   &IID_ID3D12DescriptorHeap, (void **)&st->rtv_heap));
	st->rtv_inc = ID3D12Device_GetDescriptorHandleIncrementSize(c->dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	if (win_acquire_size_deps(st, init_w, init_h))
		return 1;

	/* Scene meshes, AS, RTPSO, tonemap PSO */
	if (rt_bench_build_static(target_tris, &st->smesh) ||
	    rt_bench_build_dyn(&st->dmesh, 0.78f, -0.35f, 0.35f, 0.40f))
		return 1;
	st->static_tris = st->smesh.icount / 3;
	st->total_tris = st->static_tris + st->dmesh.icount / 3;

	if (rt_bench_upload_default(c, st->smesh.verts, (UINT64)st->smesh.vcount * 12,
				    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &st->svb) ||
	    rt_bench_upload_default(c, st->smesh.indices, (UINT64)st->smesh.icount * 4,
				    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &st->sib) ||
	    rt_upload(c, st->dmesh.verts, (UINT64)st->dmesh.vcount * 12, &st->dvb) ||
	    rt_bench_upload_default(c, st->dmesh.indices, (UINT64)st->dmesh.icount * 4,
				    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, &st->dib) ||
	    rt_buf(c, &rt_upload_heap, 256, D3D12_RESOURCE_FLAG_NONE,
		   D3D12_RESOURCE_STATE_GENERIC_READ, &st->cb_buf))
		return 1;

	rt_bench_set_tri_geom(&st->g_stat, st->svb, st->smesh.vcount, st->sib, st->smesh.icount);
	rt_bench_set_tri_geom(&st->g_dyn, st->dvb, st->dmesh.vcount, st->dib, st->dmesh.icount);
	st->in_s.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	st->in_s.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
	st->in_s.NumDescs = 1; st->in_s.pGeometryDescs = &st->g_stat;
	st->in_d.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	st->in_d.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE |
			 D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
	st->in_d.NumDescs = 1; st->in_d.pGeometryDescs = &st->g_dyn;
	st->in_t.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
	st->in_t.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE |
			 D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
	st->in_t.NumDescs = 2;

	if (rt_bench_alloc_as(c, &st->in_s, &st->sblas) ||
	    rt_bench_alloc_as(c, &st->in_d, &st->dblas) ||
	    rt_bench_alloc_as(c, &st->in_t, &st->tlas))
		return 1;

	D3D12_RAYTRACING_INSTANCE_DESC insts[2];
	memset(insts, 0, sizeof(insts));
	for (UINT i = 0; i < 2; i++) {
		rt_set_identity_3x4(insts[i].Transform);
		insts[i].InstanceID = i;
		insts[i].InstanceMask = 0xFF;
		insts[i].AccelerationStructure = ID3D12Resource_GetGPUVirtualAddress(
			i == 0 ? st->sblas.buf : st->dblas.buf);
	}
	if (rt_upload(c, insts, sizeof(insts), &st->inst_buf))
		return 1;
	st->in_t.InstanceDescs = ID3D12Resource_GetGPUVirtualAddress(st->inst_buf);

	D3D12_QUERY_HEAP_DESC qhd = { D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 10, 0 };
	if (FAILED(ID3D12Device_CreateQueryHeap(c->dev, &qhd, &IID_ID3D12QueryHeap, (void **)&st->qheap)) ||
	    rt_buf(c, &rt_readback_heap, 10 * sizeof(UINT64), D3D12_RESOURCE_FLAG_NONE,
		   D3D12_RESOURCE_STATE_COPY_DEST, &st->q_rb))
		return 1;

	if (rt_bench_make_rs(c, &st->rt_rs) || win_make_tonemap_pso(st))
		return 1;
	static const WCHAR *const exp_names[8] = {
		L"BenchPrimaryRG", L"BenchShadowRG", L"BenchBounceRG",
		L"BenchPrimaryMiss", L"BenchShadowMiss", L"BenchBounceMiss",
		L"BenchPrimaryCH", L"BenchBounceCH",
	};
	D3D12_EXPORT_DESC exps[8] = { { 0 } };
	for (int i = 0; i < 8; i++) exps[i].Name = exp_names[i];
	D3D12_DXIL_LIBRARY_DESC lib = { { rt_lib_bench, sizeof(rt_lib_bench) }, 8, exps };
	D3D12_HIT_GROUP_DESC hg0 = { L"HitBenchPrimary", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"BenchPrimaryCH", NULL };
	D3D12_HIT_GROUP_DESC hg1 = { L"HitBenchBounce", D3D12_HIT_GROUP_TYPE_TRIANGLES, NULL, L"BenchBounceCH", NULL };
	D3D12_RAYTRACING_SHADER_CONFIG sc = { 32, 8 };
	D3D12_RAYTRACING_PIPELINE_CONFIG pc = { 1 };
	D3D12_GLOBAL_ROOT_SIGNATURE grs = { st->rt_rs };
	D3D12_STATE_SUBOBJECT subs[6] = {
		{ D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY, &lib },
		{ D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &hg0 },
		{ D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP, &hg1 },
		{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG, &sc },
		{ D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG, &pc },
		{ D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE, &grs },
	};
	D3D12_STATE_OBJECT_DESC desc = { D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE, 6, subs };
	if (FAILED(ID3D12Device5_CreateStateObject(c->dev5, &desc, &IID_ID3D12StateObject, (void **)&st->so)) ||
	    FAILED(ID3D12StateObject_QueryInterface(st->so, &IID_ID3D12StateObjectProperties, (void **)&st->props))) {
		printf("  FAIL: CreateStateObject(window) failed\n");
		return 1;
	}
	const WCHAR *hg_n[2] = { L"HitBenchPrimary", L"HitBenchBounce" };
	if (rt_bench_fill_sbt(c, st->props, &exp_names[0], 1, &st->rg0) ||
	    rt_bench_fill_sbt(c, st->props, &exp_names[1], 1, &st->rg1) ||
	    rt_bench_fill_sbt(c, st->props, &exp_names[2], 1, &st->rg2) ||
	    rt_bench_fill_sbt(c, st->props, &exp_names[3], 3, &st->ms) ||
	    rt_bench_fill_sbt(c, st->props, hg_n, 2, &st->hg))
		return 1;

	if (rt_alloc_list(c, &st->alloc, &st->cl))
		return 1;

	/* Initial full AS build */
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd_s = { 0 }, bd_d = { 0 }, bd_t = { 0 };
	bd_s.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st->sblas.buf);
	bd_s.Inputs = st->in_s;
	bd_s.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st->sblas.scratch);
	ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(st->cl, &bd_s, 0, NULL);
	bd_d.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st->dblas.buf);
	bd_d.Inputs = st->in_d;
	bd_d.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st->dblas.scratch);
	ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(st->cl, &bd_d, 0, NULL);
	rt_uav_barrier(st->cl, st->sblas.buf);
	rt_uav_barrier(st->cl, st->dblas.buf);
	bd_t.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st->tlas.buf);
	bd_t.Inputs = st->in_t;
	bd_t.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st->tlas.scratch);
	ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(st->cl, &bd_t, 0, NULL);
	rt_uav_barrier(st->cl, st->tlas.buf);
	return rt_run_list(c, st->cl, "window_as_build");
}

static int win_render_frame(struct win_state *st, UINT fr, UINT sync_interval,
			    const char *save_ppm_path, double gpu_out[5])
{
	ID3D12Resource *save_rb = NULL;
	UINT64 row_pitch = 0;
	int rc = 1;

	/* Animate sphere + camera */
	float dyn_y = -0.35f + 0.18f * sinf((float)fr * 0.12f);
	float *dv = NULL;
	ID3D12Resource_Map(st->dvb, 0, NULL, (void **)&dv);
	for (UINT vi = 0; vi < st->dmesh.vcount; vi++) {
		dv[vi * 3 + 0] = st->dmesh.verts[vi * 3 + 0];
		dv[vi * 3 + 1] = st->dmesh.verts[vi * 3 + 1] + (dyn_y + 0.35f);
		dv[vi * 3 + 2] = st->dmesh.verts[vi * 3 + 2];
	}
	ID3D12Resource_Unmap(st->dvb, 0, NULL);

	struct rt_bench_cb cb;
	rt_bench_fill_cb(&cb, st->w, st->h, fr, st->static_tris, dyn_y);
	void *cb_map = NULL;
	ID3D12Resource_Map(st->cb_buf, 0, NULL, &cb_map);
	memcpy(cb_map, &cb, sizeof(cb));
	ID3D12Resource_Unmap(st->cb_buf, 0, NULL);

	if (save_ppm_path) {
		row_pitch = RT_ALIGN((UINT64)st->w * 4, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
		if (rt_buf(st->c, &rt_readback_heap, row_pitch * st->h, D3D12_RESOURCE_FLAG_NONE,
			   D3D12_RESOURCE_STATE_COPY_DEST, &save_rb))
			return 1;
	}

	UINT bb_idx = IDXGISwapChain3_GetCurrentBackBufferIndex(st->sc3);
	RT_CHECK("Reset(alloc)", ID3D12CommandAllocator_Reset(st->alloc));
	RT_CHECK("Reset(cl)", ID3D12GraphicsCommandList4_Reset(st->cl, st->alloc, NULL));

	/* 0: AS update */
	ID3D12GraphicsCommandList4_EndQuery(st->cl, st->qheap, D3D12_QUERY_TYPE_TIMESTAMP, 0);
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC ud = { 0 }, ut = { 0 };
	ud.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st->dblas.buf);
	ud.SourceAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st->dblas.buf);
	ud.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st->dblas.scratch);
	ud.Inputs = st->in_d;
	ud.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
	ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(st->cl, &ud, 0, NULL);
	rt_uav_barrier(st->cl, st->dblas.buf);
	ut.DestAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st->tlas.buf);
	ut.SourceAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st->tlas.buf);
	ut.ScratchAccelerationStructureData = ID3D12Resource_GetGPUVirtualAddress(st->tlas.scratch);
	ut.Inputs = st->in_t;
	ut.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
	ID3D12GraphicsCommandList4_BuildRaytracingAccelerationStructure(st->cl, &ut, 0, NULL);
	rt_uav_barrier(st->cl, st->tlas.buf);
	ID3D12GraphicsCommandList4_EndQuery(st->cl, st->qheap, D3D12_QUERY_TYPE_TIMESTAMP, 1);

	/* 1-3: Primary, Shadow, Bounce */
	ID3D12GraphicsCommandList4_SetPipelineState1(st->cl, st->so);
	ID3D12GraphicsCommandList4_SetComputeRootSignature(st->cl, st->rt_rs);
	ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(st->cl, 0, ID3D12Resource_GetGPUVirtualAddress(st->tlas.buf));
	ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(st->cl, 1, ID3D12Resource_GetGPUVirtualAddress(st->svb));
	ID3D12GraphicsCommandList4_SetComputeRootShaderResourceView(st->cl, 2, ID3D12Resource_GetGPUVirtualAddress(st->sib));
	ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(st->cl, 3, ID3D12Resource_GetGPUVirtualAddress(st->hit_pos));
	ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(st->cl, 4, ID3D12Resource_GetGPUVirtualAddress(st->hit_nm));
	ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(st->cl, 5, ID3D12Resource_GetGPUVirtualAddress(st->accum));
	ID3D12GraphicsCommandList4_SetComputeRootConstantBufferView(st->cl, 6, ID3D12Resource_GetGPUVirtualAddress(st->cb_buf));

	D3D12_DISPATCH_RAYS_DESC dr;
	memset(&dr, 0, sizeof(dr));
	dr.RayGenerationShaderRecord.SizeInBytes = RT_BENCH_SBT_STRIDE;
	dr.MissShaderTable.StartAddress = ID3D12Resource_GetGPUVirtualAddress(st->ms);
	dr.MissShaderTable.SizeInBytes = 3 * RT_BENCH_SBT_STRIDE;
	dr.MissShaderTable.StrideInBytes = RT_BENCH_SBT_STRIDE;
	dr.HitGroupTable.StartAddress = ID3D12Resource_GetGPUVirtualAddress(st->hg);
	dr.HitGroupTable.SizeInBytes = 2 * RT_BENCH_SBT_STRIDE;
	dr.HitGroupTable.StrideInBytes = RT_BENCH_SBT_STRIDE;
	dr.Width = st->w; dr.Height = st->h; dr.Depth = 1;

	dr.RayGenerationShaderRecord.StartAddress = ID3D12Resource_GetGPUVirtualAddress(st->rg0);
	ID3D12GraphicsCommandList4_EndQuery(st->cl, st->qheap, D3D12_QUERY_TYPE_TIMESTAMP, 2);
	ID3D12GraphicsCommandList4_DispatchRays(st->cl, &dr);
	rt_uav_barrier(st->cl, st->hit_pos);
	rt_uav_barrier(st->cl, st->hit_nm);
	rt_uav_barrier(st->cl, st->accum);
	ID3D12GraphicsCommandList4_EndQuery(st->cl, st->qheap, D3D12_QUERY_TYPE_TIMESTAMP, 3);

	dr.RayGenerationShaderRecord.StartAddress = ID3D12Resource_GetGPUVirtualAddress(st->rg1);
	ID3D12GraphicsCommandList4_EndQuery(st->cl, st->qheap, D3D12_QUERY_TYPE_TIMESTAMP, 4);
	ID3D12GraphicsCommandList4_DispatchRays(st->cl, &dr);
	rt_uav_barrier(st->cl, st->accum);
	ID3D12GraphicsCommandList4_EndQuery(st->cl, st->qheap, D3D12_QUERY_TYPE_TIMESTAMP, 5);

	dr.RayGenerationShaderRecord.StartAddress = ID3D12Resource_GetGPUVirtualAddress(st->rg2);
	ID3D12GraphicsCommandList4_EndQuery(st->cl, st->qheap, D3D12_QUERY_TYPE_TIMESTAMP, 6);
	ID3D12GraphicsCommandList4_DispatchRays(st->cl, &dr);
	rt_uav_barrier(st->cl, st->accum);
	ID3D12GraphicsCommandList4_EndQuery(st->cl, st->qheap, D3D12_QUERY_TYPE_TIMESTAMP, 7);

	/* 4: Fullscreen tone map into swap-chain back buffer */
	rt_transition(st->cl, st->accum, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
		      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
	rt_transition(st->cl, st->bb[bb_idx], D3D12_RESOURCE_STATE_PRESENT,
		      D3D12_RESOURCE_STATE_RENDER_TARGET);
	D3D12_VIEWPORT vp = { 0.0f, 0.0f, (float)st->w, (float)st->h, 0.0f, 1.0f };
	D3D12_RECT sc_rc = { 0, 0, (LONG)st->w, (LONG)st->h };
	UINT dims[4] = { st->w, st->h, 0, 0 };
	ID3D12GraphicsCommandList4_EndQuery(st->cl, st->qheap, D3D12_QUERY_TYPE_TIMESTAMP, 8);
	ID3D12GraphicsCommandList4_SetGraphicsRootSignature(st->cl, st->tone_rs);
	ID3D12GraphicsCommandList4_SetPipelineState(st->cl, st->tone_pso);
	ID3D12GraphicsCommandList4_RSSetViewports(st->cl, 1, &vp);
	ID3D12GraphicsCommandList4_RSSetScissorRects(st->cl, 1, &sc_rc);
	ID3D12GraphicsCommandList4_OMSetRenderTargets(st->cl, 1, &st->rtv[bb_idx], FALSE, NULL);
	ID3D12GraphicsCommandList4_IASetPrimitiveTopology(st->cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ID3D12GraphicsCommandList4_SetGraphicsRootShaderResourceView(st->cl, 0, ID3D12Resource_GetGPUVirtualAddress(st->accum));
	ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(st->cl, 1, 4, dims, 0);
	ID3D12GraphicsCommandList4_DrawInstanced(st->cl, 3, 1, 0, 0);
	ID3D12GraphicsCommandList4_EndQuery(st->cl, st->qheap, D3D12_QUERY_TYPE_TIMESTAMP, 9);

	rt_transition(st->cl, st->accum, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
		      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

	if (save_rb) {
		rt_transition(st->cl, st->bb[bb_idx], D3D12_RESOURCE_STATE_RENDER_TARGET,
			      D3D12_RESOURCE_STATE_COPY_SOURCE);
		D3D12_TEXTURE_COPY_LOCATION src_loc = { 0 }, dst_loc = { 0 };
		src_loc.pResource = st->bb[bb_idx];
		src_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		dst_loc.pResource = save_rb;
		dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		dst_loc.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		dst_loc.PlacedFootprint.Footprint.Width = st->w;
		dst_loc.PlacedFootprint.Footprint.Height = st->h;
		dst_loc.PlacedFootprint.Footprint.Depth = 1;
		dst_loc.PlacedFootprint.Footprint.RowPitch = (UINT)row_pitch;
		ID3D12GraphicsCommandList4_CopyTextureRegion(st->cl, &dst_loc, 0, 0, 0, &src_loc, NULL);
		rt_transition(st->cl, st->bb[bb_idx], D3D12_RESOURCE_STATE_COPY_SOURCE,
			      D3D12_RESOURCE_STATE_PRESENT);
	} else {
		rt_transition(st->cl, st->bb[bb_idx], D3D12_RESOURCE_STATE_RENDER_TARGET,
			      D3D12_RESOURCE_STATE_PRESENT);
	}

	ID3D12GraphicsCommandList4_ResolveQueryData(st->cl, st->qheap, D3D12_QUERY_TYPE_TIMESTAMP,
						    0, 10, st->q_rb, 0);
	RT_CHECK("Close(window)", ID3D12GraphicsCommandList4_Close(st->cl));
	ID3D12CommandList *lists[1] = { (ID3D12CommandList *)st->cl };
	ID3D12CommandQueue_ExecuteCommandLists(st->c->queue, 1, lists);
	UINT pflags = (sync_interval == 0 && st->tearing_used) ? DXGI_PRESENT_ALLOW_TEARING : 0u;
	RT_CHECK("Present", IDXGISwapChain3_Present(st->sc3, sync_interval, pflags));
	RT_CHECK("Signal(frame)",
		 ID3D12CommandQueue_Signal(st->c->queue, st->c->fence, ++st->c->fence_value));
	if (rt_wait(st->c, st->c->fence_value, "window_frame"))
		goto out;

	if (gpu_out) {
		double inv_ms = st->c->env.ts_freq ? (1000.0 / (double)st->c->env.ts_freq) : 0.0;
		UINT64 *ts = NULL;
		ID3D12Resource_Map(st->q_rb, 0, NULL, (void **)&ts);
		for (int p = 0; p < 5; p++)
			gpu_out[p] = (ts[p * 2 + 1] >= ts[p * 2])
				     ? (double)(ts[p * 2 + 1] - ts[p * 2]) * inv_ms : 0.0;
		ID3D12Resource_Unmap(st->q_rb, 0, NULL);
	}

	if (save_rb) {
		unsigned char *mapped = NULL;
		UINT *rgba = (UINT *)malloc((size_t)st->w * st->h * sizeof(UINT));
		if (rgba && SUCCEEDED(ID3D12Resource_Map(save_rb, 0, NULL, (void **)&mapped))) {
			for (UINT y = 0; y < st->h; y++)
				memcpy(rgba + (size_t)y * st->w, mapped + (size_t)y * row_pitch,
				       (size_t)st->w * 4);
			ID3D12Resource_Unmap(save_rb, 0, NULL);
			rt_write_ppm(save_ppm_path, st->w, st->h, rgba);
		}
		free(rgba);
	}
	rc = 0;
out:
	RT_RELEASE(save_rb);
	return rc;
}

int case_window(struct rt_ctx *c, int argc, char **argv)
{
	UINT target_w = 1280, target_h = 720, init_w = 0, init_h = 0;
	UINT tris = 65536, sync_interval = 0;
	double seconds = 5.0;
	bool do_resize = true, want_tearing = true;
	struct win_state st;
	double *dts = NULL;
	int rc = 1;

	if (!c->dev5 || !rt_tier_ok(c, D3D12_RAYTRACING_TIER_1_0)) {
		printf("  FAIL: DXR not supported\n");
		return 1;
	}
	for (int i = 0; i < argc; i++) {
		if (!strcmp(argv[i], "--res") && i + 1 < argc)
			sscanf(argv[++i], "%ux%u", &target_w, &target_h);
		else if (!strcmp(argv[i], "--resize") && i + 1 < argc)
			sscanf(argv[++i], "%ux%u", &init_w, &init_h);
		else if (!strcmp(argv[i], "--seconds") && i + 1 < argc)
			seconds = strtod(argv[++i], NULL);
		else if (!strcmp(argv[i], "--tris") && i + 1 < argc)
			tris = (UINT)strtoul(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--sync") && i + 1 < argc)
			sync_interval = (UINT)strtoul(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--no-resize"))
			do_resize = false;
		else if (!strcmp(argv[i], "--no-tearing"))
			want_tearing = false;
	}
	if (seconds < 0.5) seconds = 0.5;
	if (!do_resize) {
		init_w = target_w;
		init_h = target_h;
	} else if (!init_w || !init_h) {
		if (target_w >= 1920) { init_w = 1280; init_h = 720; }
		else if (target_w >= 1280) { init_w = 960; init_h = 540; }
		else { init_w = target_w / 2 > 64 ? target_w / 2 : 64; init_h = target_h / 2 > 64 ? target_h / 2 : 64; }
	}

	dts = (double *)malloc(WIN_MAX_SAMPLES * sizeof(double));
	if (!dts)
		return 1;
	if (win_init(c, tris, init_w, init_h, target_w, target_h, sync_interval, want_tearing, &st))
		goto out;

	/* Pre-resize frames to prove presenting works at initial size */
	UINT fr = 0;
	if (init_w != target_w || init_h != target_h) {
		for (UINT k = 0; k < 3; k++, fr++) {
			pump_messages();
			if (win_render_frame(&st, fr, sync_interval, NULL, NULL))
				goto out;
		}
		printf("  window: presented 3 frames at %ux%u, resizing once -> %ux%u\n",
		       init_w, init_h, target_w, target_h);
		fflush(stdout);
		if (win_resize(&st, target_w, target_h))
			goto out;
	}

	/* Warm-up frames at target resolution (excluded from stats) */
	for (UINT k = 0; k < 2; k++, fr++) {
		pump_messages();
		if (win_render_frame(&st, fr, sync_interval, NULL, NULL))
			goto out;
	}

	char ppm_stem[64], ppm_path[MAX_PATH], txt_path[MAX_PATH], csv_path[MAX_PATH];
	snprintf(ppm_stem, sizeof(ppm_stem), "window_%ux%u", target_w, target_h);
	rt_out_path(c, ppm_stem, "ppm", ppm_path, sizeof(ppm_path));
	rt_out_path(c, ppm_stem, "txt", txt_path, sizeof(txt_path));
	rt_out_path(c, ppm_stem, "csv", csv_path, sizeof(csv_path));

	/* Save one presented back-buffer frame cleanly before the timed loop */
	pump_messages();
	if (win_render_frame(&st, fr++, sync_interval, ppm_path, NULL))
		goto out;

	/* Timed N-second presentation loop */
	double t_start = rt_now_ms(), t_prev = t_start;
	double sum_gpu[5] = { 0 };
	UINT n_frames = 0;
	while (n_frames < WIN_MAX_SAMPLES) {
		double g[5] = { 0 };
		pump_messages();
		if (win_render_frame(&st, fr++, sync_interval, NULL, g))
			goto out;
		double t_now = rt_now_ms();
		dts[n_frames++] = t_now - t_prev;
		t_prev = t_now;
		for (int p = 0; p < 5; p++)
			sum_gpu[p] += g[p];
		if ((t_now - t_start) >= seconds * 1000.0 && n_frames >= 3)
			break;
	}
	double elapsed_s = (t_prev - t_start) / 1000.0;
	double fps = elapsed_s > 0.0 ? (double)n_frames / elapsed_s : 0.0;
	qsort(dts, n_frames, sizeof(double), cmp_dbl);
	double p50 = percentile(dts, n_frames, 50);
	double p95 = percentile(dts, n_frames, 95);
	double p99 = percentile(dts, n_frames, 99);
	double mn = dts[0], mx = dts[n_frames - 1];
	double mg[5];
	for (int p = 0; p < 5; p++)
		mg[p] = sum_gpu[p] / (double)n_frames;
	double mg_tot = mg[0] + mg[1] + mg[2] + mg[3] + mg[4];

	printf("  window res=%ux%u (resized %ux%u -> %ux%u, tris=%u, sync=%u, display_hz=%u, tearing_supported=%u, tearing_used=%u):\n",
	       target_w, target_h, init_w, init_h, target_w, target_h, st.total_tris, sync_interval,
	       st.display_hz, st.tearing_supported ? 1u : 0u, st.tearing_used ? 1u : 0u);
	printf("    frames=%u elapsed=%.3f s fps=%.2f\n", n_frames, elapsed_s, fps);
	printf("    frame_ms: median=%.3f p95=%.3f p99=%.3f min=%.3f max=%.3f\n",
	       p50, p95, p99, mn, mx);
	printf("    gpu_ms:   update=%.3f primary=%.3f shadow=%.3f bounce=%.3f tonemap=%.3f total=%.3f\n",
	       mg[0], mg[1], mg[2], mg[3], mg[4], mg_tot);
	printf("    saved_frame: %s\n", ppm_path);
	fflush(stdout);

	FILE *tf = fopen(txt_path, "w");
	if (tf) {
		rt_print_env(&c->env, tf);
		fprintf(tf,
			"res=%ux%u init_res=%ux%u tris=%u sync=%u display_hz=%u tearing_supported=%u tearing_used=%u\n"
			"frames=%u elapsed_s=%.3f fps=%.2f\n"
			"frame_ms_median=%.3f p95=%.3f p99=%.3f min=%.3f max=%.3f\n"
			"gpu_update_ms=%.3f gpu_primary_ms=%.3f gpu_shadow_ms=%.3f "
			"gpu_bounce_ms=%.3f gpu_tonemap_ms=%.3f gpu_total_ms=%.3f\n"
			"saved_frame=%s\n",
			target_w, target_h, init_w, init_h, st.total_tris, sync_interval,
			st.display_hz, st.tearing_supported ? 1u : 0u, st.tearing_used ? 1u : 0u,
			n_frames, elapsed_s, fps, p50, p95, p99, mn, mx,
			mg[0], mg[1], mg[2], mg[3], mg[4], mg_tot, ppm_path);
		fclose(tf);
	}
	FILE *cf = fopen(csv_path, "w");
	if (cf) {
		fprintf(cf,
			"arch,mode,tris,width,height,init_w,init_h,sync,display_hz,tearing_supported,tearing_used,"
			"frames,elapsed_s,fps,median_ms,p95_ms,p99_ms,min_ms,max_ms,"
			"gpu_update_ms,gpu_primary_ms,gpu_shadow_ms,gpu_bounce_ms,gpu_tonemap_ms,gpu_total_ms\n");
		fprintf(cf,
			"%s,%s,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%.3f,%.2f,%.3f,%.3f,%.3f,%.3f,%.3f,"
			"%.3f,%.3f,%.3f,%.3f,%.3f,%.3f\n",
			c->env.arch, c->env.mode, st.total_tris, target_w, target_h, init_w, init_h,
			sync_interval, st.display_hz, st.tearing_supported ? 1u : 0u, st.tearing_used ? 1u : 0u,
			n_frames, elapsed_s, fps, p50, p95, p99, mn, mx,
			mg[0], mg[1], mg[2], mg[3], mg[4], mg_tot);
		fclose(cf);
	}
	rc = 0;
out:
	win_free(&st);
	free(dts);
	return rc;
}
