// SPDX-License-Identifier: MIT
//
// d3d12wicked: plain D3D12 building-block tests modeled on WickedEngine v0.72.156
// (opaque pass, bindless pulling, sky LUTs, typed UAV formats, tonemapping,
// indirect + count buffers, append/counter, reversed depth/resolves, MRT, waves).
//
// Usage:
//   d3d12wicked [system|warp] [all | CASE ...] [--out DIR] [--timeout MS]
//   d3d12wicked list

#include "d3d12wicked.h"

const D3D12_HEAP_PROPERTIES wk_def_heap = { D3D12_HEAP_TYPE_DEFAULT, 0, 0, 1, 1 };
const D3D12_HEAP_PROPERTIES wk_up_heap  = { D3D12_HEAP_TYPE_UPLOAD, 0, 0, 1, 1 };
const D3D12_HEAP_PROPERTIES wk_rb_heap  = { D3D12_HEAP_TYPE_READBACK, 0, 0, 1, 1 };

static void maybe_debug(void)
{
	char v[8];
	ID3D12Debug *dbg = NULL;

	if (GetEnvironmentVariableA("RUXN_D3D12_DEBUG", v, sizeof(v)) != 1 || v[0] != '1')
		return;
	if (SUCCEEDED(D3D12GetDebugInterface(&IID_ID3D12Debug, (void **)&dbg))) {
		ID3D12Debug_EnableDebugLayer(dbg);
		ID3D12Debug_Release(dbg);
		printf("debug layer enabled\n");
	}
}

static IDXGIAdapter1 *pick_adapter(const char *mode, char *desc_out, size_t desc_sz)
{
	IDXGIFactory1 *fac = NULL;
	IDXGIFactory4 *fac4 = NULL;
	IDXGIAdapter1 *best = NULL, *cur = NULL;
	UINT i;

	desc_out[0] = 0;
	if (!strcmp(mode, "warp")) {
		if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory4, (void **)&fac4)))
			return NULL;
		if (FAILED(IDXGIFactory4_EnumWarpAdapter(fac4, &IID_IDXGIAdapter1, (void **)&best)))
			best = NULL;
		IDXGIFactory4_Release(fac4);
	} else {
		if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&fac)))
			return NULL;
		for (i = 0; IDXGIFactory1_EnumAdapters1(fac, i, &cur) == S_OK; i++) {
			DXGI_ADAPTER_DESC1 d;

			if (SUCCEEDED(IDXGIAdapter1_GetDesc1(cur, &d)) &&
			    !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
				if (ruxn_probe_pci_match(d.VendorId, d.DeviceId)) {
					WK_RELEASE(best);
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

		if (SUCCEEDED(IDXGIAdapter1_GetDesc1(best, &d)))
			WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, desc_out, (int)desc_sz, NULL, NULL);
	}
	return best;
}

static int wk_open(const char *mode, const char *out_dir, UINT timeout_ms, struct wk_ctx *c)
{
	static const D3D_FEATURE_LEVEL fls[] = {
		D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_11_1,
		D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_12_1,
	};
	static const D3D_SHADER_MODEL sms[] = {
		D3D_SHADER_MODEL_6_7, D3D_SHADER_MODEL_6_6, D3D_SHADER_MODEL_6_5,
		D3D_SHADER_MODEL_6_4, D3D_SHADER_MODEL_6_3, D3D_SHADER_MODEL_6_2,
		D3D_SHADER_MODEL_6_1, D3D_SHADER_MODEL_6_0,
	};
	D3D12_COMMAND_QUEUE_DESC qd;
	D3D12_FEATURE_DATA_FEATURE_LEVELS fl = { ARRAYSIZE(fls), fls, 0 };
	IDXGIAdapter1 *ad = NULL;
	UINT i;

	memset(c, 0, sizeof(*c));
	snprintf(c->mode, sizeof(c->mode), "%s", mode);
	snprintf(c->out_dir, sizeof(c->out_dir), "%s", out_dir);
	c->timeout_ms = timeout_ms ? timeout_ms : WK_TIMEOUT_MS;
	if (out_dir[0])
		CreateDirectoryA(out_dir, NULL);

	maybe_debug();
	ad = pick_adapter(mode, c->adapter_desc, sizeof(c->adapter_desc));
	if (!ad) {
		printf("FAIL: no adapter for mode %s\n", mode);
		return 1;
	}
	if (FAILED(D3D12CreateDevice((IUnknown *)ad, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&c->dev))) {
		IDXGIAdapter1_Release(ad);
		printf("FAIL: D3D12CreateDevice failed\n");
		return 1;
	}
	IDXGIAdapter1_Release(ad);

	if (SUCCEEDED(ID3D12Device_CheckFeatureSupport(c->dev, D3D12_FEATURE_FEATURE_LEVELS, &fl, sizeof(fl))))
		c->max_fl = fl.MaxSupportedFeatureLevel;
	for (i = 0; i < ARRAYSIZE(sms); i++) {
		D3D12_FEATURE_DATA_SHADER_MODEL sm = { sms[i] };

		if (SUCCEEDED(ID3D12Device_CheckFeatureSupport(c->dev, D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm)))) {
			c->max_sm = sm.HighestShaderModel;
			break;
		}
	}

	memset(&qd, 0, sizeof(qd));
	qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	WK_CHECK("CreateCommandQueue", ID3D12Device_CreateCommandQueue(c->dev, &qd, &IID_ID3D12CommandQueue, (void **)&c->queue));
	WK_CHECK("CreateFence", ID3D12Device_CreateFence(c->dev, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&c->fence));
	c->event = CreateEventA(NULL, FALSE, FALSE, NULL);
	if (!c->event) {
		printf("FAIL: CreateEventA\n");
		return 1;
	}
	c->inc_srv = ID3D12Device_GetDescriptorHandleIncrementSize(c->dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	c->inc_rtv = ID3D12Device_GetDescriptorHandleIncrementSize(c->dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	c->inc_dsv = ID3D12Device_GetDescriptorHandleIncrementSize(c->dev, D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
	c->inc_smp = ID3D12Device_GetDescriptorHandleIncrementSize(c->dev, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);

	printf("d3d12wicked mode=%s adapter=%s fl=0x%x sm=0x%x\n",
	       c->mode, c->adapter_desc, (unsigned)c->max_fl, (unsigned)c->max_sm);
	return 0;
}

static void wk_close(struct wk_ctx *c)
{
	if (c->event) {
		CloseHandle(c->event);
		c->event = NULL;
	}
	WK_RELEASE(c->fence);
	WK_RELEASE(c->queue);
	WK_RELEASE(c->dev);
}

void wk_out_path(const struct wk_ctx *c, const char *stem, const char *ext, char *dst, size_t dst_sz)
{
	if (c->out_dir[0])
		snprintf(dst, dst_sz, "%s\\%s.%s", c->out_dir, stem, ext);
	else
		snprintf(dst, dst_sz, "%s.%s", stem, ext);
}

int wk_write_ppm(const char *path, UINT w, UINT h, const UINT *rgba)
{
	FILE *f = fopen(path, "wb");
	unsigned char *row;
	UINT x, y;

	if (!f) {
		printf("  FAIL: open %s\n", path);
		return 1;
	}
	row = (unsigned char *)malloc((size_t)w * 3u);
	if (!row) {
		fclose(f);
		return 1;
	}
	fprintf(f, "P6\n%u %u\n255\n", w, h);
	for (y = 0; y < h; y++) {
		for (x = 0; x < w; x++) {
			UINT p = rgba[y * w + x];

			row[x * 3 + 0] = (unsigned char)(p & 0xFFu);
			row[x * 3 + 1] = (unsigned char)((p >> 8) & 0xFFu);
			row[x * 3 + 2] = (unsigned char)((p >> 16) & 0xFFu);
		}
		fwrite(row, 1, (size_t)w * 3u, f);
	}
	free(row);
	fclose(f);
	return 0;
}

// The event serves all waits, and one that was given up still sets it later.
// So only the fence says that the work is done.
static bool fence_reached(struct wk_ctx *c, UINT64 val, DWORD limit_ms)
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

int wk_wait(struct wk_ctx *c, UINT64 val, const char *label)
{
	if (ID3D12Fence_GetCompletedValue(c->fence) >= val)
		return 0;
	WK_CHECK("SetEventOnCompletion", ID3D12Fence_SetEventOnCompletion(c->fence, val, c->event));
	if (fence_reached(c, val, c->timeout_ms))
		return 0;
	printf("  FAIL: fence timeout (%u ms) at %s\n", c->timeout_ms, label);
	fflush(stdout);
	// The next case must not begin while the GPU still works on this one.
	if (!fence_reached(c, val, WK_GIVE_UP_MS)) {
		printf("  FAIL: still not done after %u ms more, the cases after this one are left out\n", WK_GIVE_UP_MS);
		fflush(stdout);
		ExitProcess(3);
	}
	return 1;
}

int wk_alloc_list(struct wk_ctx *c, ID3D12CommandAllocator **alloc, ID3D12GraphicsCommandList4 **cl)
{
	WK_CHECK("CreateCommandAllocator",
		 ID3D12Device_CreateCommandAllocator(c->dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
						     &IID_ID3D12CommandAllocator, (void **)alloc));
	WK_CHECK("CreateCommandList",
		 ID3D12Device_CreateCommandList(c->dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
						*alloc, NULL, &IID_ID3D12GraphicsCommandList4, (void **)cl));
	return 0;
}

int wk_run_list(struct wk_ctx *c, ID3D12GraphicsCommandList4 *cl, const char *label)
{
	ID3D12CommandList *lists[1];

	WK_CHECK("Close", ID3D12GraphicsCommandList4_Close(cl));
	lists[0] = (ID3D12CommandList *)cl;
	ID3D12CommandQueue_ExecuteCommandLists(c->queue, 1, lists);
	c->fence_val++;
	WK_CHECK("Signal", ID3D12CommandQueue_Signal(c->queue, c->fence, c->fence_val));
	return wk_wait(c, c->fence_val, label);
}

int wk_buf(struct wk_ctx *c, const D3D12_HEAP_PROPERTIES *hp, UINT64 bytes,
	   D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state, ID3D12Resource **out)
{
	D3D12_RESOURCE_DESC d;

	memset(&d, 0, sizeof(d));
	d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
	d.Width = bytes ? bytes : 256;
	d.Height = 1;
	d.DepthOrArraySize = 1;
	d.MipLevels = 1;
	d.SampleDesc.Count = 1;
	d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
	d.Flags = flags;
	return FAILED(ID3D12Device_CreateCommittedResource(c->dev, hp, D3D12_HEAP_FLAG_NONE, &d,
							   state, NULL, &IID_ID3D12Resource, (void **)out))
		       ? 1
		       : 0;
}

int wk_tex2d(struct wk_ctx *c, UINT w, UINT h, UINT16 arr, UINT16 mips, UINT samples,
	     DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
	     const D3D12_CLEAR_VALUE *cv, ID3D12Resource **out)
{
	D3D12_RESOURCE_DESC d;

	memset(&d, 0, sizeof(d));
	d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
	d.Width = w;
	d.Height = h;
	d.DepthOrArraySize = arr;
	d.MipLevels = mips;
	d.Format = fmt;
	d.SampleDesc.Count = samples;
	d.Flags = flags;
	return FAILED(ID3D12Device_CreateCommittedResource(c->dev, &wk_def_heap, D3D12_HEAP_FLAG_NONE,
							   &d, state, cv, &IID_ID3D12Resource, (void **)out))
		       ? 1
		       : 0;
}

int wk_tex3d(struct wk_ctx *c, UINT w, UINT h, UINT16 depth, DXGI_FORMAT fmt,
	     D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state, ID3D12Resource **out)
{
	D3D12_RESOURCE_DESC d;

	memset(&d, 0, sizeof(d));
	d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
	d.Width = w;
	d.Height = h;
	d.DepthOrArraySize = depth;
	d.MipLevels = 1;
	d.Format = fmt;
	d.SampleDesc.Count = 1;
	d.Flags = flags;
	return FAILED(ID3D12Device_CreateCommittedResource(c->dev, &wk_def_heap, D3D12_HEAP_FLAG_NONE,
							   &d, state, NULL, &IID_ID3D12Resource, (void **)out))
		       ? 1
		       : 0;
}

int wk_upload_buf(struct wk_ctx *c, const void *data, UINT64 bytes, ID3D12Resource **out)
{
	void *p = NULL;
	D3D12_RANGE r = { 0, 0 };

	if (wk_buf(c, &wk_up_heap, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, out))
		return 1;
	WK_CHECK("Map upload", ID3D12Resource_Map(*out, 0, &r, &p));
	memcpy(p, data, (size_t)bytes);
	ID3D12Resource_Unmap(*out, 0, NULL);
	return 0;
}

int wk_readback_buf(struct wk_ctx *c, ID3D12Resource *src, D3D12_RESOURCE_STATES state,
		    UINT64 bytes, void *dst)
{
	ID3D12Resource *rb = NULL;
	ID3D12CommandAllocator *al = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	void *p = NULL;
	D3D12_RANGE r = { 0, (SIZE_T)bytes };
	int err = 1;

	if (wk_buf(c, &wk_rb_heap, bytes, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &rb))
		goto out;
	if (wk_alloc_list(c, &al, &cl))
		goto out;
	if (state != D3D12_RESOURCE_STATE_COPY_SOURCE)
		wk_barrier_tr(cl, src, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
	ID3D12GraphicsCommandList4_CopyBufferRegion(cl, rb, 0, src, 0, bytes);
	if (state != D3D12_RESOURCE_STATE_COPY_SOURCE)
		wk_barrier_tr(cl, src, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
	if (wk_run_list(c, cl, "readback_buf"))
		goto out;
	if (FAILED(ID3D12Resource_Map(rb, 0, &r, &p)))
		goto out;
	memcpy(dst, p, (size_t)bytes);
	ID3D12Resource_Unmap(rb, 0, NULL);
	err = 0;
out:
	WK_RELEASE(cl);
	WK_RELEASE(al);
	WK_RELEASE(rb);
	return err;
}

int wk_upload_tex2d(struct wk_ctx *c, ID3D12Resource *dst, D3D12_RESOURCE_STATES state,
		    UINT w, UINT h, UINT bpp, const void *data)
{
	UINT pitch = (UINT)WK_ALIGN((UINT64)w * bpp, 256u);
	UINT64 total = (UINT64)pitch * h;
	ID3D12Resource *up = NULL;
	ID3D12CommandAllocator *al = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	D3D12_TEXTURE_COPY_LOCATION sloc, dloc;
	D3D12_RESOURCE_DESC td;
	D3D12_RANGE r = { 0, 0 };
	unsigned char *p = NULL;
	UINT y;
	int err = 1;

	td = ID3D12Resource_GetDesc(dst);
	if (wk_buf(c, &wk_up_heap, total, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, &up))
		goto out;
	if (FAILED(ID3D12Resource_Map(up, 0, &r, (void **)&p)))
		goto out;
	for (y = 0; y < h; y++)
		memcpy(p + (size_t)y * pitch, (const unsigned char *)data + (size_t)y * w * bpp, (size_t)w * bpp);
	ID3D12Resource_Unmap(up, 0, NULL);

	if (wk_alloc_list(c, &al, &cl))
		goto out;
	if (state != D3D12_RESOURCE_STATE_COPY_DEST)
		wk_barrier_tr(cl, dst, state, D3D12_RESOURCE_STATE_COPY_DEST);
	memset(&sloc, 0, sizeof(sloc));
	sloc.pResource = up;
	sloc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	sloc.PlacedFootprint.Footprint.Format = td.Format;
	sloc.PlacedFootprint.Footprint.Width = w;
	sloc.PlacedFootprint.Footprint.Height = h;
	sloc.PlacedFootprint.Footprint.Depth = 1;
	sloc.PlacedFootprint.Footprint.RowPitch = pitch;
	memset(&dloc, 0, sizeof(dloc));
	dloc.pResource = dst;
	dloc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	dloc.SubresourceIndex = 0;
	ID3D12GraphicsCommandList4_CopyTextureRegion(cl, &dloc, 0, 0, 0, &sloc, NULL);
	if (state != D3D12_RESOURCE_STATE_COPY_DEST)
		wk_barrier_tr(cl, dst, D3D12_RESOURCE_STATE_COPY_DEST, state);
	if (wk_run_list(c, cl, "upload_tex2d"))
		goto out;
	err = 0;
out:
	WK_RELEASE(cl);
	WK_RELEASE(al);
	WK_RELEASE(up);
	return err;
}

int wk_readback_tex2d_rgba8(struct wk_ctx *c, ID3D12Resource *src, D3D12_RESOURCE_STATES state,
			    UINT w, UINT h, UINT *rgba)
{
	UINT pitch = (UINT)WK_ALIGN((UINT64)w * 4u, 256u);
	UINT64 total = (UINT64)pitch * h;
	ID3D12Resource *rb = NULL;
	ID3D12CommandAllocator *al = NULL;
	ID3D12GraphicsCommandList4 *cl = NULL;
	D3D12_TEXTURE_COPY_LOCATION sloc, dloc;
	D3D12_RESOURCE_DESC td;
	D3D12_RANGE r = { 0, (SIZE_T)total };
	unsigned char *p = NULL;
	UINT y;
	int err = 1;

	td = ID3D12Resource_GetDesc(src);
	if (wk_buf(c, &wk_rb_heap, total, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, &rb))
		goto out;
	if (wk_alloc_list(c, &al, &cl))
		goto out;
	if (state != D3D12_RESOURCE_STATE_COPY_SOURCE)
		wk_barrier_tr(cl, src, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
	memset(&sloc, 0, sizeof(sloc));
	sloc.pResource = src;
	sloc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
	sloc.SubresourceIndex = 0;
	memset(&dloc, 0, sizeof(dloc));
	dloc.pResource = rb;
	dloc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
	dloc.PlacedFootprint.Footprint.Format = td.Format;
	dloc.PlacedFootprint.Footprint.Width = w;
	dloc.PlacedFootprint.Footprint.Height = h;
	dloc.PlacedFootprint.Footprint.Depth = 1;
	dloc.PlacedFootprint.Footprint.RowPitch = pitch;
	ID3D12GraphicsCommandList4_CopyTextureRegion(cl, &dloc, 0, 0, 0, &sloc, NULL);
	if (state != D3D12_RESOURCE_STATE_COPY_SOURCE)
		wk_barrier_tr(cl, src, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
	if (wk_run_list(c, cl, "readback_tex2d"))
		goto out;
	if (FAILED(ID3D12Resource_Map(rb, 0, &r, (void **)&p)))
		goto out;
	for (y = 0; y < h; y++)
		memcpy(rgba + (size_t)y * w, p + (size_t)y * pitch, (size_t)w * 4u);
	ID3D12Resource_Unmap(rb, 0, NULL);
	err = 0;
out:
	WK_RELEASE(cl);
	WK_RELEASE(al);
	WK_RELEASE(rb);
	return err;
}

void wk_barrier_tr(ID3D12GraphicsCommandList4 *cl, ID3D12Resource *res,
		   D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
	D3D12_RESOURCE_BARRIER b;

	if (before == after)
		return;
	memset(&b, 0, sizeof(b));
	b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
	b.Transition.pResource = res;
	b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
	b.Transition.StateBefore = before;
	b.Transition.StateAfter = after;
	ID3D12GraphicsCommandList4_ResourceBarrier(cl, 1, &b);
}

void wk_barrier_uav(ID3D12GraphicsCommandList4 *cl, ID3D12Resource *res)
{
	D3D12_RESOURCE_BARRIER b;

	memset(&b, 0, sizeof(b));
	b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
	b.UAV.pResource = res;
	ID3D12GraphicsCommandList4_ResourceBarrier(cl, 1, &b);
}

void wk_barrier_alias(ID3D12GraphicsCommandList4 *cl, ID3D12Resource *before, ID3D12Resource *after)
{
	D3D12_RESOURCE_BARRIER b;

	memset(&b, 0, sizeof(b));
	b.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
	b.Aliasing.pResourceBefore = before;
	b.Aliasing.pResourceAfter = after;
	ID3D12GraphicsCommandList4_ResourceBarrier(cl, 1, &b);
}

int wk_make_rs_from_blob(struct wk_ctx *c, const unsigned char *blob, size_t sz, ID3D12RootSignature **out)
{
	WK_CHECK("CreateRootSignature",
		 ID3D12Device_CreateRootSignature(c->dev, 0, blob, sz, &IID_ID3D12RootSignature, (void **)out));
	return 0;
}

int wk_make_cs_pso(struct wk_ctx *c, ID3D12RootSignature *rs, const unsigned char *blob, size_t sz,
		   ID3D12PipelineState **out)
{
	D3D12_COMPUTE_PIPELINE_STATE_DESC d;

	memset(&d, 0, sizeof(d));
	d.pRootSignature = rs;
	d.CS.pShaderBytecode = blob;
	d.CS.BytecodeLength = sz;
	WK_CHECK("CreateComputePipelineState",
		 ID3D12Device_CreateComputePipelineState(c->dev, &d, &IID_ID3D12PipelineState, (void **)out));
	return 0;
}

int wk_make_heap(struct wk_ctx *c, D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count, BOOL shader_vis,
		 ID3D12DescriptorHeap **out)
{
	D3D12_DESCRIPTOR_HEAP_DESC hd;

	memset(&hd, 0, sizeof(hd));
	hd.Type = type;
	hd.NumDescriptors = count;
	hd.Flags = shader_vis ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
	WK_CHECK("CreateDescriptorHeap",
		 ID3D12Device_CreateDescriptorHeap(c->dev, &hd, &IID_ID3D12DescriptorHeap, (void **)out));
	return 0;
}

D3D12_CPU_DESCRIPTOR_HANDLE wk_cpu(ID3D12DescriptorHeap *h, UINT inc, UINT idx)
{
	D3D12_CPU_DESCRIPTOR_HANDLE r = ID3D12DescriptorHeap_GetCPUDescriptorHandleForHeapStart(h);

	r.ptr += (SIZE_T)idx * inc;
	return r;
}

D3D12_GPU_DESCRIPTOR_HANDLE wk_gpu(ID3D12DescriptorHeap *h, UINT inc, UINT idx)
{
	D3D12_GPU_DESCRIPTOR_HANDLE r = ID3D12DescriptorHeap_GetGPUDescriptorHandleForHeapStart(h);

	r.ptr += (UINT64)idx * inc;
	return r;
}

uint16_t wk_f32_to_f16(float f)
{
	uint32_t x;
	uint32_t sign, exp, mant;

	memcpy(&x, &f, 4);
	sign = (x >> 16) & 0x8000u;
	exp = (x >> 23) & 0xFFu;
	mant = x & 0x7FFFFFu;
	if (exp == 0xFFu)
		return (uint16_t)(sign | 0x7C00u | (mant ? 1u : 0u));
	if (exp <= 112u)
		return (uint16_t)sign;
	if (exp >= 143u)
		return (uint16_t)(sign | 0x7BFFu);
	return (uint16_t)(sign | ((exp - 112u) << 10) | (mant >> 13));
}

uint32_t wk_pack_rgb9e5(float r, float g, float b)
{
	float mx;
	int e;
	double scale;
	uint32_t rm, gm, bm;

	if (r < 0.0f) r = 0.0f;
	if (g < 0.0f) g = 0.0f;
	if (b < 0.0f) b = 0.0f;
	mx = r > g ? r : g;
	if (b > mx) mx = b;
	if (mx < 1e-10f)
		return 0u;
	e = (int)floor(log2((double)mx)) + 1 + 15;
	if (e < 0) e = 0;
	if (e > 31) e = 31;
	scale = ldexp(1.0, e - 15 - 9);
	rm = (uint32_t)floor((double)r / scale + 0.5);
	gm = (uint32_t)floor((double)g / scale + 0.5);
	bm = (uint32_t)floor((double)b / scale + 0.5);
	if (rm > 511u) rm = 511u;
	if (gm > 511u) gm = 511u;
	if (bm > 511u) bm = 511u;
	return rm | (gm << 9) | (bm << 18) | ((uint32_t)e << 27);
}

struct wk_case {
	const char *name;
	int (*fn)(struct wk_ctx *);
};

static const struct wk_case wk_cases[] = {
	{ "bindless_cmp_mix",    wk_case_bindless_cmp_mix },
	{ "ib_placed_alias",     wk_case_ib_placed_alias },
	{ "pull_copyq_256m",     wk_case_pull_copyq_256m },
	{ "d32s8_passes",        wk_case_d32s8_passes },
	{ "uav_formats",         wk_case_uav_formats },
	{ "sky_lut",             wk_case_sky_lut },
	{ "bindless_pull",       wk_case_bindless_pull },
	{ "mip_array_uav",       wk_case_mip_array_uav },
	{ "indirect_count",      wk_case_indirect_count },
	{ "append_counter",      wk_case_append_counter },
	{ "root_pack",           wk_case_root_pack },
	{ "depth_rev_resolve",   wk_case_depth_rev_resolve },
	{ "depth_copy_typeless", wk_case_depth_copy_typeless },
	{ "mrt_pass",            wk_case_mrt_pass },
	{ "wave_ops",            wk_case_wave_ops },
	{ "alias_256m_all",      wk_case_alias_256m_all },
	{ "wicked_vertex_pull",  wk_case_wicked_vertex_pull },
	{ "bindless_bc_cube",    wk_case_bindless_bc_cube },
	{ "rgb32_tbuffer",       wk_case_rgb32_tbuffer },
	/* Opt-in isolated case (refused by kosm op 0x43 error 4 on A-system10): */
	{ "depth_msaa_resolve",  wk_case_depth_msaa_resolve },
};

int main(int argc, char **argv)
{
	const char *mode = "system";
	const char *out_dir = "";
	UINT timeout_ms = WK_TIMEOUT_MS;
	const char *want[32];
	int nwant = 0;
	struct wk_ctx c;
	int i, j, passed = 0, failed = 0;

	if (argc >= 2 && !strcmp(argv[1], "list")) {
		for (i = 0; i < (int)ARRAYSIZE(wk_cases); i++)
			printf("%s\n", wk_cases[i].name);
		return 0;
	}

	i = 1;
	if (i < argc && (!strcmp(argv[i], "system") || !strcmp(argv[i], "warp")))
		mode = argv[i++];

	for (; i < argc; i++) {
		if (!strcmp(argv[i], "--out") && i + 1 < argc) {
			out_dir = argv[++i];
		} else if (!strcmp(argv[i], "--timeout") && i + 1 < argc) {
			timeout_ms = (UINT)strtoul(argv[++i], NULL, 0);
		} else if (!strcmp(argv[i], "all")) {
			nwant = 0;
		} else if (nwant < (int)ARRAYSIZE(want)) {
			want[nwant++] = argv[i];
		}
	}

	if (wk_open(mode, out_dir, timeout_ms, &c))
		return 1;

	if (nwant == 0) {
		for (i = 0; i < (int)ARRAYSIZE(wk_cases); i++) {
			if (!strcmp(wk_cases[i].name, "depth_msaa_resolve"))
				continue;
			printf("\n--- CASE %s ---\n", wk_cases[i].name);
			fflush(stdout);
			if (wk_cases[i].fn(&c) == 0) {
				printf("CASE %s: PASS\n", wk_cases[i].name);
				passed++;
			} else {
				printf("CASE %s: FAIL\n", wk_cases[i].name);
				failed++;
			}
			fflush(stdout);
		}
	} else {
		for (i = 0; i < nwant; i++) {
			bool found = false;

			for (j = 0; j < (int)ARRAYSIZE(wk_cases); j++) {
				if (!strcmp(want[i], wk_cases[j].name)) {
					found = true;
					printf("\n--- CASE %s ---\n", wk_cases[j].name);
					fflush(stdout);
					if (wk_cases[j].fn(&c) == 0) {
						printf("CASE %s: PASS\n", wk_cases[j].name);
						passed++;
					} else {
						printf("CASE %s: FAIL\n", wk_cases[j].name);
						failed++;
					}
					fflush(stdout);
					break;
				}
			}
			if (!found) {
				printf("FAIL: unknown case '%s'\n", want[i]);
				failed++;
			}
		}
	}

	printf("\nd3d12wicked summary: %d/%d passed (%d failed)\n", passed, passed + failed, failed);
	wk_close(&c);
	return failed ? 1 : 0;
}
