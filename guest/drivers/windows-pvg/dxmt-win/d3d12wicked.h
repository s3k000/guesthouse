// SPDX-License-Identifier: MIT
// Shared helpers and case declarations for d3d12wicked:
// Plain D3D12 building-block tests modeled on WickedEngine v0.72.156.

#ifndef D3D12WICKED_H
#define D3D12WICKED_H

#define WIDL_C_INLINE_WRAPPERS
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_5.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "../probe_pci_ids.h"

#define WK_W 64u
#define WK_H 64u
#define WK_TIMEOUT_MS 15000u
#define WK_GIVE_UP_MS		60000u	// after a timeout
#define WK_ALIGN(v, a) (((UINT64)(v) + ((UINT64)(a) - 1u)) & ~((UINT64)(a) - 1u))

#define WK_CHECK(what, call) \
	do { \
		HRESULT hr__ = (call); \
		if (FAILED(hr__)) { \
			printf("  FAIL: %s failed: 0x%08lx\n", (what), (unsigned long)hr__); \
			return 1; \
		} \
	} while (0)

#define WK_RELEASE(p) \
	do { \
		if (p) { \
			IUnknown_Release((IUnknown *)(p)); \
			(p) = NULL; \
		} \
	} while (0)

struct wk_ctx {
	ID3D12Device *dev;
	ID3D12CommandQueue *queue;
	ID3D12Fence *fence;
	HANDLE event;
	UINT64 fence_val;
	UINT timeout_ms;
	char out_dir[MAX_PATH];
	char mode[16];
	char adapter_desc[128];
	D3D_FEATURE_LEVEL max_fl;
	D3D_SHADER_MODEL max_sm;
	UINT inc_srv;
	UINT inc_rtv;
	UINT inc_dsv;
	UINT inc_smp;
};

extern const D3D12_HEAP_PROPERTIES wk_def_heap;
extern const D3D12_HEAP_PROPERTIES wk_up_heap;
extern const D3D12_HEAP_PROPERTIES wk_rb_heap;

/* Core helpers (d3d12wicked.c) */
void wk_out_path(const struct wk_ctx *c, const char *stem, const char *ext, char *dst, size_t dst_sz);
int wk_write_ppm(const char *path, UINT w, UINT h, const UINT *rgba);
int wk_wait(struct wk_ctx *c, UINT64 val, const char *label);
int wk_alloc_list(struct wk_ctx *c, ID3D12CommandAllocator **alloc, ID3D12GraphicsCommandList4 **cl);
int wk_run_list(struct wk_ctx *c, ID3D12GraphicsCommandList4 *cl, const char *label);
int wk_buf(struct wk_ctx *c, const D3D12_HEAP_PROPERTIES *hp, UINT64 bytes,
	   D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state, ID3D12Resource **out);
int wk_tex2d(struct wk_ctx *c, UINT w, UINT h, UINT16 arr, UINT16 mips, UINT samples,
	     DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
	     const D3D12_CLEAR_VALUE *cv, ID3D12Resource **out);
int wk_tex3d(struct wk_ctx *c, UINT w, UINT h, UINT16 depth, DXGI_FORMAT fmt,
	     D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state, ID3D12Resource **out);
int wk_upload_buf(struct wk_ctx *c, const void *data, UINT64 bytes, ID3D12Resource **out);
int wk_readback_buf(struct wk_ctx *c, ID3D12Resource *src, D3D12_RESOURCE_STATES state,
		    UINT64 bytes, void *dst);
int wk_upload_tex2d(struct wk_ctx *c, ID3D12Resource *dst, D3D12_RESOURCE_STATES state,
		    UINT w, UINT h, UINT bpp, const void *data);
int wk_readback_tex2d_rgba8(struct wk_ctx *c, ID3D12Resource *src, D3D12_RESOURCE_STATES state,
			    UINT w, UINT h, UINT *rgba);
void wk_barrier_tr(ID3D12GraphicsCommandList4 *cl, ID3D12Resource *res,
		   D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after);
void wk_barrier_uav(ID3D12GraphicsCommandList4 *cl, ID3D12Resource *res);
void wk_barrier_alias(ID3D12GraphicsCommandList4 *cl, ID3D12Resource *before, ID3D12Resource *after);
int wk_make_rs_from_blob(struct wk_ctx *c, const unsigned char *blob, size_t sz, ID3D12RootSignature **out);
int wk_make_cs_pso(struct wk_ctx *c, ID3D12RootSignature *rs, const unsigned char *blob, size_t sz,
		   ID3D12PipelineState **out);
int wk_make_heap(struct wk_ctx *c, D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count, BOOL shader_vis,
		 ID3D12DescriptorHeap **out);
D3D12_CPU_DESCRIPTOR_HANDLE wk_cpu(ID3D12DescriptorHeap *h, UINT inc, UINT idx);
D3D12_GPU_DESCRIPTOR_HANDLE wk_gpu(ID3D12DescriptorHeap *h, UINT inc, UINT idx);
uint16_t wk_f32_to_f16(float f);
uint32_t wk_pack_rgb9e5(float r, float g, float b);

/* Cases (d3d12wicked_uav.c, d3d12wicked_pull.c, d3d12wicked_pass.c) */
int wk_case_uav_formats(struct wk_ctx *c);
int wk_case_mip_array_uav(struct wk_ctx *c);
int wk_case_sky_lut(struct wk_ctx *c);
int wk_case_bindless_pull(struct wk_ctx *c);
int wk_case_indirect_count(struct wk_ctx *c);
int wk_case_append_counter(struct wk_ctx *c);
int wk_case_root_pack(struct wk_ctx *c);
int wk_case_depth_rev_resolve(struct wk_ctx *c);
int wk_case_d32s8_passes(struct wk_ctx *c);
int wk_case_mrt_pass(struct wk_ctx *c);
int wk_case_wave_ops(struct wk_ctx *c);
int wk_case_bindless_cmp_mix(struct wk_ctx *c);
int wk_case_ib_placed_alias(struct wk_ctx *c);
int wk_case_pull_copyq_256m(struct wk_ctx *c);
int wk_case_depth_copy_typeless(struct wk_ctx *c);
int wk_case_depth_msaa_resolve(struct wk_ctx *c);
int wk_case_alias_256m_all(struct wk_ctx *c);
int wk_case_wicked_vertex_pull(struct wk_ctx *c);
int wk_case_bindless_bc_cube(struct wk_ctx *c);
int wk_case_rgb32_tbuffer(struct wk_ctx *c);

#endif
