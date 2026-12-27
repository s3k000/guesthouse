// SPDX-License-Identifier: MIT
//
// d3d12rt: DirectX Raytracing (DXR 1.0 / 1.1) correctness test suite and
// benchmark. Built for native ARM64 (d3d12rt.exe) and x64 (d3d12rt-x64.exe).
//
// Usage:
//   d3d12rt [system|warp|dxmt] CASE [--out DIR] [--width N] [--height N] [--timeout MS]
//   d3d12rt [system|warp|dxmt] bench [--out DIR] [--tris N] [--res WxH] [--frames N] [--runs N]
//   d3d12rt list

#include "d3d12rt.h"

typedef HRESULT (WINAPI *PFN_RT_CREATE_FACTORY)(REFIID, void **);
typedef HRESULT (WINAPI *PFN_RT_SERIALIZE_RS)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC *, ID3DBlob **, ID3DBlob **);

static PFN_RT_CREATE_FACTORY pfn_create_factory;
static PFN_D3D12_CREATE_DEVICE pfn_create_device;
static PFN_RT_SERIALIZE_RS pfn_serialize_rs;

HRESULT rt_create_factory(REFIID riid, void **out)
{
	return pfn_create_factory ? pfn_create_factory(riid, out) : E_FAIL;
}

const D3D12_HEAP_PROPERTIES rt_default_heap = { D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1 };
const D3D12_HEAP_PROPERTIES rt_upload_heap = { D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1 };
const D3D12_HEAP_PROPERTIES rt_readback_heap = { D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1 };

static void copy_module_path(const WCHAR *mod_name, char *dst, size_t dst_sz)
{
	HMODULE m = GetModuleHandleW(mod_name);
	WCHAR wpath[MAX_PATH];

	dst[0] = 0;
	if (!m)
		return;
	if (GetModuleFileNameW(m, wpath, MAX_PATH) > 0)
		WideCharToMultiByte(CP_UTF8, 0, wpath, -1, dst, (int)dst_sz, NULL, NULL);
}

static bool load_dxmt_local(void)
{
	WCHAR folder[MAX_PATH], path[MAX_PATH], *slash;
	const WCHAR *names[3] = { L"winemetal.dll", L"ruxndxgi.dll", L"ruxnd3d12.dll" };
	HMODULE m[3];
	int i;

	GetModuleFileNameW(NULL, folder, MAX_PATH);
	slash = wcsrchr(folder, L'\\');
	if (slash)
		*slash = 0;
	for (i = 0; i < 3; i++) {
		swprintf(path, MAX_PATH, L"%ls\\%ls", folder, names[i]);
		m[i] = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
		if (!m[i]) {
			printf("loading %ls failed: %lu\n", path, GetLastError());
			return false;
		}
	}
	pfn_create_factory = (PFN_RT_CREATE_FACTORY)(void *)GetProcAddress(m[1], "CreateDXGIFactory1");
	pfn_create_device = (PFN_D3D12_CREATE_DEVICE)(void *)GetProcAddress(m[2], "D3D12CreateDevice");
	pfn_serialize_rs = (PFN_RT_SERIALIZE_RS)(void *)GetProcAddress(m[2], "D3D12SerializeVersionedRootSignature");
	return pfn_create_factory && pfn_create_device && pfn_serialize_rs;
}

static void maybe_enable_debug(void)
{
	char val[8];
	ID3D12Debug *dbg = NULL;

	if (GetEnvironmentVariableA("RUXN_D3D12_DEBUG", val, sizeof(val)) != 1 || val[0] != '1')
		return;
	if (SUCCEEDED(D3D12GetDebugInterface(&IID_ID3D12Debug, (void **)&dbg))) {
		ID3D12Debug_EnableDebugLayer(dbg);
		ID3D12Debug_Release(dbg);
		printf("debug layer enabled\n");
	}
}

static IDXGIAdapter1 *pick_adapter(const char *mode, struct rt_env_info *env)
{
	IDXGIFactory1 *fac = NULL;
	IDXGIFactory4 *fac4 = NULL;
	IDXGIAdapter1 *best = NULL, *cur = NULL;
	UINT i;

	if (!strcmp(mode, "warp")) {
		if (FAILED(pfn_create_factory(&IID_IDXGIFactory4, (void **)&fac4)))
			return NULL;
		if (FAILED(IDXGIFactory4_EnumWarpAdapter(fac4, &IID_IDXGIAdapter1, (void **)&best)))
			best = NULL;
		IDXGIFactory4_Release(fac4);
	} else {
		if (FAILED(pfn_create_factory(&IID_IDXGIFactory1, (void **)&fac)))
			return NULL;
		/* Prefer ruxnwddm PCI ID first; fall back to first non-software adapter
		 * so DXVK + vkd3d-proton over ruxnvk.dll (Apple vendor 0x106B) works. */
		for (i = 0; IDXGIFactory1_EnumAdapters1(fac, i, &cur) == S_OK; i++) {
			DXGI_ADAPTER_DESC1 d;

			if (SUCCEEDED(IDXGIAdapter1_GetDesc1(cur, &d)) &&
			    !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
				if (ruxn_probe_pci_match(d.VendorId, d.DeviceId)) {
					RT_RELEASE(best);
					best = cur;
					break;
				}
				if (!best) {
					best = cur;
					continue;
				}
			}
			IDXGIAdapter1_Release(cur);
		}
		IDXGIFactory1_Release(fac);
	}
	if (best) {
		DXGI_ADAPTER_DESC1 d;

		if (SUCCEEDED(IDXGIAdapter1_GetDesc1(best, &d))) {
			WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, env->adapter_desc,
					    (int)sizeof(env->adapter_desc), NULL, NULL);
			env->vendor_id = d.VendorId;
			env->device_id = d.DeviceId;
			env->dedicated_mb = (UINT64)d.DedicatedVideoMemory >> 20;
			env->shared_mb = (UINT64)d.SharedSystemMemory >> 20;
		}
	}
	return best;
}

const char *rt_fl_name(D3D_FEATURE_LEVEL fl)
{
	switch (fl) {
	case D3D_FEATURE_LEVEL_11_0: return "11_0";
	case D3D_FEATURE_LEVEL_11_1: return "11_1";
	case D3D_FEATURE_LEVEL_12_0: return "12_0";
	case D3D_FEATURE_LEVEL_12_1: return "12_1";
	case D3D_FEATURE_LEVEL_12_2: return "12_2";
	default: return "unknown";
	}
}

const char *rt_tier_name(D3D12_RAYTRACING_TIER t)
{
	switch (t) {
	case D3D12_RAYTRACING_TIER_NOT_SUPPORTED: return "NOT_SUPPORTED";
	case D3D12_RAYTRACING_TIER_1_0: return "1_0";
	case D3D12_RAYTRACING_TIER_1_1: return "1_1";
	default: return "unknown";
	}
}

static void query_caps_summary(struct rt_ctx *c)
{
	static const D3D_FEATURE_LEVEL fls[] = {
		D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_11_1,
		D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_2,
	};
	static const D3D_SHADER_MODEL sms[] = {
		D3D_SHADER_MODEL_6_7, D3D_SHADER_MODEL_6_6, D3D_SHADER_MODEL_6_5,
		D3D_SHADER_MODEL_6_4, D3D_SHADER_MODEL_6_3, D3D_SHADER_MODEL_6_2,
		D3D_SHADER_MODEL_6_1, D3D_SHADER_MODEL_6_0, D3D_SHADER_MODEL_5_1,
	};
	D3D12_FEATURE_DATA_FEATURE_LEVELS fl = { ARRAYSIZE(fls), fls, 0 };
	D3D12_FEATURE_DATA_D3D12_OPTIONS5 o5;
	UINT i;

	if (SUCCEEDED(ID3D12Device_CheckFeatureSupport(c->dev, D3D12_FEATURE_FEATURE_LEVELS, &fl, sizeof(fl))))
		c->env.max_fl = fl.MaxSupportedFeatureLevel;
	for (i = 0; i < ARRAYSIZE(sms); i++) {
		D3D12_FEATURE_DATA_SHADER_MODEL sm = { sms[i] };

		if (SUCCEEDED(ID3D12Device_CheckFeatureSupport(c->dev, D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm)))) {
			c->env.max_sm = sm.HighestShaderModel;
			break;
		}
	}
	memset(&o5, 0, sizeof(o5));
	if (SUCCEEDED(ID3D12Device_CheckFeatureSupport(c->dev, D3D12_FEATURE_D3D12_OPTIONS5, &o5, sizeof(o5))))
		c->env.rt_tier = o5.RaytracingTier;
}

void rt_print_env(const struct rt_env_info *e, FILE *f)
{
	fprintf(f, "arch=%s mode=%s\n", e->arch, e->mode);
	fprintf(f, "adapter=%s (0x%04x:0x%04x, %llu MB VRAM, %llu MB shared)\n",
		e->adapter_desc[0] ? e->adapter_desc : "(none)", e->vendor_id, e->device_id,
		(unsigned long long)e->dedicated_mb, (unsigned long long)e->shared_mb);
	fprintf(f, "feature_level=%s shader_model=%x.%x raytracing_tier=%s\n",
		rt_fl_name(e->max_fl), e->max_sm >> 4, e->max_sm & 0xf, rt_tier_name(e->rt_tier));
	fprintf(f, "d3d12_dll=%s\n", e->d3d12_path[0] ? e->d3d12_path : "(none)");
	if (e->d3d12core_path[0])
		fprintf(f, "d3d12core_dll=%s\n", e->d3d12core_path);
	fprintf(f, "dxgi_dll=%s\n", e->dxgi_path[0] ? e->dxgi_path : "(none)");
	if (e->umd_path[0])
		fprintf(f, "driver_umd=%s\n", e->umd_path);
	if (e->vk_path[0])
		fprintf(f, "driver_vk=%s\n", e->vk_path);
	fprintf(f, "timestamp_freq_hz=%llu\n", (unsigned long long)e->ts_freq);
}

bool rt_tier_ok(const struct rt_ctx *c, D3D12_RAYTRACING_TIER need)
{
	if (c->env.rt_tier >= need)
		return true;
	if (c->force_dxr) {
		printf("  NOTE: skipping Options5 tier check (reported %s, force_dxr=1)\n",
		       rt_tier_name(c->env.rt_tier));
		return true;
	}
	return false;
}

int rt_open(const char *mode, UINT width, UINT height, UINT timeout_ms, const char *out_dir,
	    bool force_dxr, struct rt_ctx *c)
{
	D3D12_COMMAND_QUEUE_DESC qd = { D3D12_COMMAND_LIST_TYPE_DIRECT, 0, 0, 0 };
	IDXGIAdapter1 *adapter = NULL;

	memset(c, 0, sizeof(*c));
	c->width = width ? width : RT_DEFAULT_W;
	c->height = height ? height : RT_DEFAULT_H;
	c->timeout_ms = timeout_ms ? timeout_ms : RT_DEFAULT_TIMEOUT_MS;
	c->force_dxr = force_dxr || !strcmp(mode, "dxmt");
	snprintf(c->out_dir, sizeof(c->out_dir), "%s", out_dir && out_dir[0] ? out_dir : ".");
#if defined(_M_ARM64) || defined(__aarch64__)
	snprintf(c->env.arch, sizeof(c->env.arch), "arm64");
#elif defined(_M_AMD64) || defined(__x86_64__)
	snprintf(c->env.arch, sizeof(c->env.arch), "x64");
#else
	snprintf(c->env.arch, sizeof(c->env.arch), "other");
#endif
	snprintf(c->env.mode, sizeof(c->env.mode), "%s", mode);

	if (!strcmp(mode, "dxmt")) {
		if (!load_dxmt_local())
			return 1;
		IDXGIAdapter1 *tmp_ad = pick_adapter("system", &c->env);
		RT_RELEASE(tmp_ad);
	} else {
		maybe_enable_debug();
		pfn_create_factory = CreateDXGIFactory1;
		pfn_create_device = D3D12CreateDevice;
		pfn_serialize_rs = D3D12SerializeVersionedRootSignature;
		adapter = pick_adapter(mode, &c->env);
		if (!adapter) {
			printf("FAIL: no suitable adapter for mode '%s'\n", mode);
			return 1;
		}
	}
	/* Request minimum feature level 11_0 so vkd3d-proton (11_1 without sparse
	 * overrides), native driver (12_1), and WARP (12_1) all open cleanly. */
	RT_CHECK("D3D12CreateDevice(11_0)",
		 pfn_create_device((IUnknown *)adapter, D3D_FEATURE_LEVEL_11_0,
				   &IID_ID3D12Device, (void **)&c->dev));
	RT_RELEASE(adapter);

	if (FAILED(ID3D12Device_QueryInterface(c->dev, &IID_ID3D12Device5, (void **)&c->dev5)))
		c->dev5 = NULL;
	if (FAILED(ID3D12Device_QueryInterface(c->dev, &IID_ID3D12InfoQueue, (void **)&c->info)))
		c->info = NULL;

	RT_CHECK("CreateCommandQueue",
		 ID3D12Device_CreateCommandQueue(c->dev, &qd, &IID_ID3D12CommandQueue, (void **)&c->queue));
	RT_CHECK("CreateFence",
		 ID3D12Device_CreateFence(c->dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&c->fence));
	c->event = CreateEventW(NULL, FALSE, FALSE, NULL);
	if (!c->event)
		return 1;
	ID3D12CommandQueue_GetTimestampFrequency(c->queue, &c->env.ts_freq);

	query_caps_summary(c);
	if (!strcmp(mode, "dxmt")) {
		copy_module_path(L"ruxnd3d12.dll", c->env.d3d12_path, sizeof(c->env.d3d12_path));
		copy_module_path(L"ruxndxgi.dll", c->env.dxgi_path, sizeof(c->env.dxgi_path));
		copy_module_path(L"winemetal.dll", c->env.umd_path, sizeof(c->env.umd_path));
	} else {
		copy_module_path(L"d3d12.dll", c->env.d3d12_path, sizeof(c->env.d3d12_path));
		copy_module_path(L"d3d12core.dll", c->env.d3d12core_path, sizeof(c->env.d3d12core_path));
		copy_module_path(L"dxgi.dll", c->env.dxgi_path, sizeof(c->env.dxgi_path));
		copy_module_path(L"ruxnumd.dll", c->env.umd_path, sizeof(c->env.umd_path));
		if (!c->env.umd_path[0])
			copy_module_path(L"d3d10warp.dll", c->env.umd_path, sizeof(c->env.umd_path));
		copy_module_path(L"ruxnvk.dll", c->env.vk_path, sizeof(c->env.vk_path));
	}
	return 0;
}

void rt_close(struct rt_ctx *c)
{
	rt_debug_flush(c);
	if (c->event) {
		CloseHandle(c->event);
		c->event = NULL;
	}
	RT_RELEASE(c->fence);
	RT_RELEASE(c->queue);
	RT_RELEASE(c->info);
	RT_RELEASE(c->dev5);
	RT_RELEASE(c->dev);
}

void rt_debug_flush(struct rt_ctx *c)
{
	UINT64 i, n;

	if (!c->info)
		return;
	n = ID3D12InfoQueue_GetNumStoredMessages(c->info);
	for (i = 0; i < n; i++) {
		SIZE_T bytes = 0;
		D3D12_MESSAGE *m;

		ID3D12InfoQueue_GetMessage(c->info, i, NULL, &bytes);
		m = (D3D12_MESSAGE *)malloc(bytes);
		if (m && SUCCEEDED(ID3D12InfoQueue_GetMessage(c->info, i, m, &bytes)))
			printf("  debug: %.*s\n", (int)m->DescriptionByteLength, m->pDescription);
		free(m);
	}
	ID3D12InfoQueue_ClearStoredMessages(c->info);
}

void rt_out_path(const struct rt_ctx *c, const char *stem, const char *ext, char *dst, size_t dst_sz)
{
	CreateDirectoryA(c->out_dir, NULL);
	snprintf(dst, dst_sz, "%s\\%s.%s", c->out_dir, stem, ext);
}

int rt_write_ppm(const char *path, UINT w, UINT h, const UINT *rgba)
{
	FILE *f = fopen(path, "wb");
	unsigned char *row;
	UINT y, x;

	if (!f) {
		printf("  FAIL: cannot open %s for write\n", path);
		return 1;
	}
	fprintf(f, "P6\n%u %u\n255\n", w, h);
	row = (unsigned char *)malloc((size_t)w * 3);
	if (!row) {
		fclose(f);
		return 1;
	}
	for (y = 0; y < h; y++) {
		for (x = 0; x < w; x++) {
			UINT p = rgba[y * w + x];
			row[3 * x + 0] = (unsigned char)(p & 0xFFu);
			row[3 * x + 1] = (unsigned char)((p >> 8) & 0xFFu);
			row[3 * x + 2] = (unsigned char)((p >> 16) & 0xFFu);
		}
		fwrite(row, 1, (size_t)w * 3, f);
	}
	free(row);
	fclose(f);
	return 0;
}

// The event serves all waits, and one that was given up still sets it later.
// So only the fence says that the work is done.
static bool fence_reached(struct rt_ctx *c, UINT64 val, DWORD limit_ms)
{
	ULONGLONG start = GetTickCount64(), gone;

	while (ID3D12Fence_GetCompletedValue(c->fence) < val) {
		gone = GetTickCount64() - start;
		if (gone >= limit_ms)
			return false;
		WaitForSingleObject(c->event, limit_ms - (DWORD)gone);
	}
	return true;
}

int rt_wait(struct rt_ctx *c, UINT64 val, const char *label)
{
	if (ID3D12Fence_GetCompletedValue(c->fence) >= val)
		return 0;
	RT_CHECK("SetEventOnCompletion", ID3D12Fence_SetEventOnCompletion(c->fence, val, c->event));
	if (fence_reached(c, val, c->timeout_ms))
		return 0;
	printf("  FAIL: fence timeout after %u ms (%s, completed=%llu/%llu)\n", c->timeout_ms, label ? label : "?",
	       (unsigned long long)ID3D12Fence_GetCompletedValue(c->fence), (unsigned long long)val);
	fflush(stdout);
	// The next case must not begin while the GPU still works on this one.
	if (!fence_reached(c, val, RT_GIVE_UP_MS)) {
		printf("  FAIL: still not done after %u ms more, the cases after this one are left out\n", RT_GIVE_UP_MS);
		fflush(stdout);
		ExitProcess(3);
	}
	return 1;
}

int rt_alloc_list(struct rt_ctx *c, ID3D12CommandAllocator **alloc, ID3D12GraphicsCommandList4 **cl)
{
	RT_CHECK("CreateCommandAllocator",
		 ID3D12Device_CreateCommandAllocator(c->dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
						     &IID_ID3D12CommandAllocator, (void **)alloc));
	RT_CHECK("CreateCommandList4",
		 ID3D12Device_CreateCommandList(c->dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, *alloc, NULL,
						&IID_ID3D12GraphicsCommandList4, (void **)cl));
	return 0;
}

int rt_run_list(struct rt_ctx *c, ID3D12GraphicsCommandList4 *cl, const char *label)
{
	ID3D12CommandList *lists[1] = { (ID3D12CommandList *)cl };

	RT_CHECK("Close", ID3D12GraphicsCommandList4_Close(cl));
	ID3D12CommandQueue_ExecuteCommandLists(c->queue, 1, lists);
	RT_CHECK("Signal", ID3D12CommandQueue_Signal(c->queue, c->fence, ++c->fence_value));
	return rt_wait(c, c->fence_value, label);
}

int rt_buf(struct rt_ctx *c, const D3D12_HEAP_PROPERTIES *hp, UINT64 bytes, D3D12_RESOURCE_FLAGS flags,
	   D3D12_RESOURCE_STATES state, ID3D12Resource **out)
{
	D3D12_RESOURCE_DESC rd;

	memset(&rd, 0, sizeof(rd));
	rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	rd.Width = bytes ? bytes : 256;
	rd.Height = 1;
	rd.DepthOrArraySize = 1;
	rd.MipLevels = 1;
	rd.SampleDesc.Count = 1;
	rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	rd.Flags = flags;
	RT_CHECK("CreateCommittedResource(buf)",
		 ID3D12Device_CreateCommittedResource(c->dev, hp, D3D12_HEAP_FLAG_NONE, &rd, state, NULL,
						      &IID_ID3D12Resource, (void **)out));
	return 0;
}

int rt_upload(struct rt_ctx *c, const void *data, UINT64 bytes, ID3D12Resource **out)
{
	void *p = NULL;
	UINT64 sz = bytes ? bytes : 256;

	if (rt_buf(c, &rt_upload_heap, sz, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, out))
		return 1;
	RT_CHECK("Map(upload)", ID3D12Resource_Map(*out, 0, NULL, &p));
	if (data && bytes)
		memcpy(p, data, (size_t)bytes);
	ID3D12Resource_Unmap(*out, 0, NULL);
	return 0;
}

int rt_readback(struct rt_ctx *c, ID3D12Resource *src, D3D12_RESOURCE_STATES src_state, UINT64 bytes, void *dst)
{
	ID3D12Resource *rb = NULL;
	ID3D12CommandAllocator *alloc = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	void *p = NULL;
	int rc = 1;

	if (rt_buf(c, &rt_readback_heap, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &rb))
		goto out;
	if (rt_alloc_list(c, &alloc, &cl))
		goto out;
	if (src_state != D3D12_RESOURCE_STATE_COPY_SOURCE)
		rt_transition(cl, src, src_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
	ID3D12GraphicsCommandList4_CopyBufferRegion(cl, rb, 0, src, 0, bytes);
	if (src_state != D3D12_RESOURCE_STATE_COPY_SOURCE)
		rt_transition(cl, src, D3D12_RESOURCE_STATE_COPY_SOURCE, src_state);
	if (rt_run_list(c, cl, "readback"))
		goto out;
	if (FAILED(ID3D12Resource_Map(rb, 0, NULL, &p)))
		goto out;
	memcpy(dst, p, (size_t)bytes);
	ID3D12Resource_Unmap(rb, 0, NULL);
	rc = 0;
out:
	RT_RELEASE(cl);
	RT_RELEASE(alloc);
	RT_RELEASE(rb);
	return rc;
}

void rt_uav_barrier(ID3D12GraphicsCommandList4 *cl, ID3D12Resource *res)
{
	D3D12_RESOURCE_BARRIER b;

	memset(&b, 0, sizeof(b));
	b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
	b.UAV.pResource = res;
	ID3D12GraphicsCommandList4_ResourceBarrier(cl, 1, &b);
}

void rt_transition(ID3D12GraphicsCommandList4 *cl, ID3D12Resource *res, D3D12_RESOURCE_STATES before,
		   D3D12_RESOURCE_STATES after)
{
	D3D12_RESOURCE_BARRIER b;

	memset(&b, 0, sizeof(b));
	b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	b.Transition.pResource = res;
	b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	b.Transition.StateBefore = before;
	b.Transition.StateAfter = after;
	ID3D12GraphicsCommandList4_ResourceBarrier(cl, 1, &b);
}

int rt_make_rs(struct rt_ctx *c, const D3D12_ROOT_PARAMETER *params, UINT count,
	       D3D12_ROOT_SIGNATURE_FLAGS flags, ID3D12RootSignature **out)
{
	D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc;
	ID3DBlob *blob = NULL, *err = NULL;
	HRESULT hr;

	memset(&desc, 0, sizeof(desc));
	desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
	desc.Desc_1_0.NumParameters = count;
	desc.Desc_1_0.pParameters = params;
	desc.Desc_1_0.Flags = flags;
	hr = pfn_serialize_rs(&desc, &blob, &err);
	if (FAILED(hr)) {
		printf("  FAIL: SerializeRootSignature: 0x%08lx %s\n", (unsigned long)hr,
		       err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "");
		RT_RELEASE(err);
		return 1;
	}
	hr = ID3D12Device_CreateRootSignature(c->dev, 0, ID3D10Blob_GetBufferPointer(blob),
					      ID3D10Blob_GetBufferSize(blob), &IID_ID3D12RootSignature,
					      (void **)out);
	RT_RELEASE(blob);
	RT_RELEASE(err);
	if (FAILED(hr)) {
		printf("  FAIL: CreateRootSignature: 0x%08lx\n", (unsigned long)hr);
		return 1;
	}
	return 0;
}

uint16_t rt_f32_to_f16(float f)
{
	uint32_t x;
	uint16_t sign;
	int exp;
	uint32_t mant;

	memcpy(&x, &f, 4);
	sign = (uint16_t)((x >> 16) & 0x8000u);
	exp = (int)((x >> 23) & 0xFFu) - 127 + 15;
	mant = x & 0x007FFFFFu;
	if (exp <= 0) {
		if (exp < -10)
			return sign;
		mant = (mant | 0x00800000u) >> (1 - exp);
		return (uint16_t)(sign | ((mant + 0x00001000u) >> 13));
	}
	if (exp >= 31)
		return (uint16_t)(sign | 0x7C00u);
	return (uint16_t)(sign | ((uint16_t)exp << 10) | ((mant + 0x00001000u) >> 13));
}

double rt_now_ms(void)
{
	static LARGE_INTEGER freq;
	LARGE_INTEGER now;

	if (!freq.QuadPart)
		QueryPerformanceFrequency(&freq);
	QueryPerformanceCounter(&now);
	return (double)now.QuadPart * 1000.0 / (double)freq.QuadPart;
}

struct case_entry {
	const char *name;
	int (*fn)(struct rt_ctx *c);
	bool in_all;
};

static int run_rec1(struct rt_ctx *c) { return case_rt_rec(c, 1); }
static int run_rec2(struct rt_ctx *c) { return case_rt_rec(c, 2); }
static int run_rec4(struct rt_ctx *c) { return case_rt_rec(c, 4); }

static const struct case_entry g_cases[] = {
	{ "caps",              case_caps,              true  },
	{ "as_build",          case_as_build,          true  },
	{ "as_update_compact", case_as_update_compact, true  },
	{ "rq_cs",             case_rq_cs,             true  },
	{ "rq_cs_table",       case_rq_cs_table,       true  },
	{ "rq_ps",             case_rq_ps,             true  },
	{ "rt_basic",          case_rt_basic,          true  },
	{ "rt_anyhit",         case_rt_anyhit,         true  },
	{ "rt_aabb",           case_rt_aabb,           true  },
	{ "rt_callable",       case_rt_callable,       true  },
	{ "rt_local_rs",       case_rt_local_rs,       true  },
	{ "rt_rec1",           run_rec1,               false },
	{ "rt_rec2",           run_rec2,               false },
	{ "rt_rec4",           run_rec4,               false },
	{ "rt_recursion",      case_rt_recursion,      true  },
	{ "rt_instances",      case_rt_instances,      true  },
	{ "rt_indirect",       case_rt_indirect,       true  },
	{ "rt_vformats",       case_rt_vformats,       true  },
	{ "rt_many_hg",        case_rt_many_hg,        true  },
	{ "rt_many_inst",      case_rt_many_inst,      true  },
	{ "rt_tex_sample",     case_rt_tex_sample,     true  },
	{ "rt_async_multi",    case_rt_async_multi,    true  },
	{ "rt_big_payload",    case_rt_big_payload,    true  },
	{ "ue4_rhi_check",     case_ue4_rhi_check,     false },
	{ "rt_add_mt",         case_rt_add_mt,         true  },
	{ "rt_sbt_rewrite",    case_rt_sbt_rewrite,    true  },
	{ "rt_stream_blas",    case_rt_stream_blas,    true  },
	{ "rt_tlas_rebuild",   case_rt_tlas_rebuild,   true  },
	{ "rt_big_heap",       case_rt_big_heap,       true  },
	{ "rt_hybrid_frame",   case_rt_hybrid_frame,   true  },
	{ "rt_loops",          case_rt_loops,          true  },
	{ "rt_sm66",           case_rt_sm66,           true  },
	{ "rt_call_nested",    case_rt_call_nested,    true  },
	{ "rt_as_barrier",     case_rt_as_barrier,     true  },
	{ "rt_blas_pool",      case_rt_blas_pool,      true  },
	{ "rt_alias_mtq",      case_rt_alias_mtq,      true  },
	{ "rt_many_hg_scale",  case_rt_many_hg_scale,  true  },
	{ "rt_indirect_nested",case_rt_indirect_nested,true  },
	{ "rt_null_as",        case_rt_null_as,        false },
	{ "rt_records",        case_rt_records,        false },
};

static void print_usage(void)
{
	printf("usage: d3d12rt [system|warp|dxmt] CASE|all|stress|engine|review|bench|bench_rec|bench_cpu|window|soak|list [options]\n"
	       "options:\n"
	       "  --out DIR       output folder for .ppm / .txt / .csv (default: .)\n"
	       "  --width N       image width for test cases (default: 64)\n"
	       "  --height N      image height for test cases (default: 64)\n"
	       "  --timeout MS    fence wait timeout in ms (default: 10000)\n"
	       "  --force-dxr     skip Options5 RaytracingTier check (default on in dxmt mode)\n"
	       "bench options:\n"
	       "  --suite cmp     run 132k and 264k tris at 720p and 1080p\n"
	       "  --tris N        triangle target (default suite: 4k, 65k, 131k, 262k)\n"
	       "  --res WxH       resolution (default suite: 512x512, 1280x720, 1920x1080)\n"
	       "  --frames N      timed frames per run (default: 6)\n"
	       "  --warmup N      warm-up frames excluded (default: 2)\n"
	       "  --runs N        measured runs per config (default: 3)\n"
	       "  --batch-ms MS   target ms per batched CPU-fence phase (default: 200)\n"
	       "bench_rec options:\n"
	       "  --res WxH       resolution (default: 1280x720)\n"
	       "  --grid N        plane tessellation grid (default: 64 -> 32k tris)\n"
	       "  --depth 1..4    recursion depth (default: 4)\n"
	       "  --runs N        measured runs (default: 3)\n"
	       "  --batch-ms MS   target ms per batch (default: 200)\n"
	       "bench_cpu options:\n"
	       "  --updates N     small BLAS updates per frame (default: 64)\n"
	       "  --tlas-updates N TLAS updates per frame (default: 8)\n"
	       "  --dispatches N  small DispatchRays per frame (default: 64)\n"
	       "  --disp-size N   side length of each DispatchRays (default: 16)\n"
	       "  --frames N      timed frames per run (default: 40)\n"
	       "  --warmup N      warm-up frames excluded (default: 8)\n"
	       "  --runs N        measured runs (default: 3)\n"
	       "window options:\n"
	       "  --res WxH       target swap-chain resolution (default: 1280x720)\n"
	       "  --resize WxH    initial size before single resize to --res (auto if omitted)\n"
	       "  --seconds N     timed duration at target size in seconds (default: 5)\n"
	       "  --tris N        triangle target for bench scene (default: 65536)\n"
	       "  --sync 0|1      DXGI Present sync interval (default: 0)\n"
	       "  --no-tearing    do not use DXGI_PRESENT_ALLOW_TEARING when sync=0\n"
	       "soak options:\n"
	       "  --seconds N     soak duration in seconds (default: 600)\n"
	       "  --res WxH       internal G-buffer/RT resolution (default: 512x288)\n"
	       "  --stream N      BLASes created, compacted, and released per frame (default: 4)\n");
}

int main(int argc, char **argv)
{
	const char *mode = "system";
	const char *target = NULL;
	const char *out_dir = ".";
	UINT width = RT_DEFAULT_W, height = RT_DEFAULT_H, timeout_ms = RT_DEFAULT_TIMEOUT_MS;
	bool force_dxr = false;
	int argi = 1;
	struct rt_ctx c;
	int rc = 0;

	if (argc < 2) {
		print_usage();
		return 2;
	}
	if (!strcmp(argv[argi], "list")) {
		for (size_t i = 0; i < ARRAYSIZE(g_cases); i++)
			printf("%s\n", g_cases[i].name);
		printf("stress\nengine\nreview\nbench\nbench_rec\nbench_cpu\nwindow\nsoak\nall\n");
		return 0;
	}
	if (!strcmp(argv[argi], "system") || !strcmp(argv[argi], "warp") || !strcmp(argv[argi], "dxmt")) {
		mode = argv[argi++];
	}
	if (argi >= argc) {
		print_usage();
		return 2;
	}
	target = argv[argi++];

	/* Parse common options (bench parses its own extra flags too). */
	int bench_argi = argi;
	for (int i = argi; i < argc; i++) {
		if (!strcmp(argv[i], "--out") && i + 1 < argc) {
			out_dir = argv[++i];
		} else if (!strcmp(argv[i], "--width") && i + 1 < argc) {
			width = (UINT)strtoul(argv[++i], NULL, 10);
		} else if (!strcmp(argv[i], "--height") && i + 1 < argc) {
			height = (UINT)strtoul(argv[++i], NULL, 10);
		} else if (!strcmp(argv[i], "--timeout") && i + 1 < argc) {
			timeout_ms = (UINT)strtoul(argv[++i], NULL, 10);
		} else if (!strcmp(argv[i], "--force-dxr")) {
			force_dxr = true;
		}
	}

	if (rt_open(mode, width, height, timeout_ms, out_dir, force_dxr, &c)) {
		printf("CASE %s: FAIL (device init)\n", target);
		return 1;
	}
	rt_print_env(&c.env, stdout);
	fflush(stdout);

	if (!strcmp(target, "bench")) {
		rc = case_bench(&c, argc - bench_argi, argv + bench_argi);
		printf("CASE bench: %s\n", rc == 0 ? "PASS" : "FAIL");
	} else if (!strcmp(target, "bench_rec")) {
		rc = case_bench_rec(&c, argc - bench_argi, argv + bench_argi);
		printf("CASE bench_rec: %s\n", rc == 0 ? "PASS" : "FAIL");
	} else if (!strcmp(target, "bench_cpu")) {
		rc = case_bench_cpu(&c, argc - bench_argi, argv + bench_argi);
		printf("CASE bench_cpu: %s\n", rc == 0 ? "PASS" : "FAIL");
	} else if (!strcmp(target, "window")) {
		rc = case_window(&c, argc - bench_argi, argv + bench_argi);
		printf("CASE window: %s\n", rc == 0 ? "PASS" : "FAIL");
	} else if (!strcmp(target, "soak")) {
		rc = case_soak(&c, argc - bench_argi, argv + bench_argi);
		printf("CASE soak: %s\n", rc == 0 ? "PASS" : "FAIL");
	} else if (!strcmp(target, "engine")) {
		static const char *const enames[] = {
			"rt_add_mt", "rt_sbt_rewrite", "rt_stream_blas",
			"rt_tlas_rebuild", "rt_big_heap", "rt_hybrid_frame"
		};
		int failed = 0, total = 0;
		for (size_t e = 0; e < ARRAYSIZE(enames); e++) {
			for (size_t i = 0; i < ARRAYSIZE(g_cases); i++) {
				if (strcmp(g_cases[i].name, enames[e]) != 0)
					continue;
				total++;
				printf("\n--- CASE %s ---\n", g_cases[i].name);
				fflush(stdout);
				int r = g_cases[i].fn(&c);
				rt_debug_flush(&c);
				printf("CASE %s: %s\n", g_cases[i].name, r == 0 ? "PASS" : "FAIL");
				fflush(stdout);
				if (r != 0) failed++;
			}
		}
		printf("\nd3d12rt engine summary: %d/%d passed (%d failed)\n", total - failed, total, failed);
		rc = failed ? 1 : 0;
	} else if (!strcmp(target, "review")) {
		static const char *const rnames[] = {
			"rt_loops", "rt_sm66", "rt_call_nested", "rt_as_barrier",
			"rt_blas_pool", "rt_alias_mtq", "rt_many_hg_scale", "rt_indirect_nested"
		};
		int failed = 0, total = 0;
		for (size_t r = 0; r < ARRAYSIZE(rnames); r++) {
			for (size_t i = 0; i < ARRAYSIZE(g_cases); i++) {
				if (strcmp(g_cases[i].name, rnames[r]) != 0)
					continue;
				total++;
				printf("\n--- CASE %s ---\n", g_cases[i].name);
				fflush(stdout);
				int res = g_cases[i].fn(&c);
				rt_debug_flush(&c);
				printf("CASE %s: %s\n", g_cases[i].name, res == 0 ? "PASS" : "FAIL");
				fflush(stdout);
				if (res != 0)
					failed++;
			}
		}
		printf("\nd3d12rt review summary: %d/%d passed (%d failed)\n", total - failed, total, failed);
		rc = failed ? 1 : 0;
	} else if (!strcmp(target, "stress")) {
		static const char *const snames[] = {
			"rt_many_hg", "rt_many_inst", "rt_tex_sample", "rt_async_multi", "rt_big_payload"
		};
		int failed = 0, total = 0;
		for (size_t s = 0; s < ARRAYSIZE(snames); s++) {
			for (size_t i = 0; i < ARRAYSIZE(g_cases); i++) {
				if (strcmp(g_cases[i].name, snames[s]) != 0)
					continue;
				total++;
				printf("\n--- CASE %s ---\n", g_cases[i].name);
				fflush(stdout);
				int r = g_cases[i].fn(&c);
				rt_debug_flush(&c);
				printf("CASE %s: %s\n", g_cases[i].name, r == 0 ? "PASS" : "FAIL");
				fflush(stdout);
				if (r != 0)
					failed++;
			}
		}
		printf("\nd3d12rt stress summary: %d/%d passed (%d failed)\n", total - failed, total, failed);
		rc = failed ? 1 : 0;
	} else if (!strcmp(target, "all")) {
		int failed = 0, total = 0;
		for (size_t i = 0; i < ARRAYSIZE(g_cases); i++) {
			if (!g_cases[i].in_all)
				continue;
			total++;
			printf("\n--- CASE %s ---\n", g_cases[i].name);
			fflush(stdout);
			int r = g_cases[i].fn(&c);
			rt_debug_flush(&c);
			printf("CASE %s: %s\n", g_cases[i].name, r == 0 ? "PASS" : "FAIL");
			fflush(stdout);
			if (r != 0)
				failed++;
		}
		printf("\nd3d12rt summary: %d/%d passed (%d failed)\n", total - failed, total, failed);
		rc = failed ? 1 : 0;
	} else {
		bool found = false;
		for (size_t i = 0; i < ARRAYSIZE(g_cases); i++) {
			if (!strcmp(g_cases[i].name, target)) {
				found = true;
				rc = g_cases[i].fn(&c);
				rt_debug_flush(&c);
				printf("CASE %s: %s\n", target, rc == 0 ? "PASS" : "FAIL");
				break;
			}
		}
		if (!found) {
			printf("unknown case '%s' (try 'd3d12rt list')\n", target);
			rc = 2;
		}
	}

	rt_close(&c);
	return rc;
}
