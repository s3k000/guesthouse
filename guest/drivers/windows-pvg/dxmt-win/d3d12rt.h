// SPDX-License-Identifier: MIT
//
// Shared context, helpers, and case declarations for d3d12rt:
// DXR 1.0 / 1.1 correctness test suite and benchmark.

#ifndef D3D12RT_H
#define D3D12RT_H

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

#define RT_DEFAULT_W 64u
#define RT_DEFAULT_H 64u
#define RT_DEFAULT_TIMEOUT_MS 10000u
#define RT_GIVE_UP_MS		60000u	// after a timeout

#define RT_ALIGN(v, a) (((UINT64)(v) + ((UINT64)(a) - 1u)) & ~((UINT64)(a) - 1u))

#define RT_CHECK(what, call) \
	do { \
		HRESULT hr__ = (call); \
		if (FAILED(hr__)) { \
			printf("  FAIL: %s failed: 0x%08lx\n", (what), (unsigned long)hr__); \
			return 1; \
		} \
	} while (0)

#define RT_RELEASE(p) \
	do { \
		if (p) { \
			IUnknown_Release((IUnknown *)(p)); \
			(p) = NULL; \
		} \
	} while (0)

struct rt_env_info {
	char arch[16];
	char mode[16];
	char d3d12_path[MAX_PATH];
	char d3d12core_path[MAX_PATH];
	char dxgi_path[MAX_PATH];
	char umd_path[MAX_PATH];
	char vk_path[MAX_PATH];
	char adapter_desc[128];
	UINT vendor_id;
	UINT device_id;
	UINT64 dedicated_mb;
	UINT64 shared_mb;
	D3D_FEATURE_LEVEL max_fl;
	D3D_SHADER_MODEL max_sm;
	D3D12_RAYTRACING_TIER rt_tier;
	UINT64 ts_freq;
};

struct rt_ctx {
	ID3D12Device *dev;
	ID3D12Device5 *dev5;
	ID3D12CommandQueue *queue;
	ID3D12Fence *fence;
	HANDLE event;
	UINT64 fence_value;
	UINT timeout_ms;
	ID3D12InfoQueue *info;
	struct rt_env_info env;
	char out_dir[MAX_PATH];
	UINT width;
	UINT height;
	bool force_dxr;
};

struct rt_as_buf {
	ID3D12Resource *buf;
	ID3D12Resource *scratch;
	UINT64 size;
	UINT64 scratch_size;
	UINT64 update_scratch_size;
};

extern const D3D12_HEAP_PROPERTIES rt_default_heap;
extern const D3D12_HEAP_PROPERTIES rt_upload_heap;
extern const D3D12_HEAP_PROPERTIES rt_readback_heap;

/* Context & environment helpers (d3d12rt.c) */
HRESULT rt_create_factory(REFIID riid, void **out);
int rt_open(const char *mode, UINT width, UINT height, UINT timeout_ms, const char *out_dir,
	    bool force_dxr, struct rt_ctx *c);
bool rt_tier_ok(const struct rt_ctx *c, D3D12_RAYTRACING_TIER need);
void rt_close(struct rt_ctx *c);
void rt_debug_flush(struct rt_ctx *c);
const char *rt_fl_name(D3D_FEATURE_LEVEL fl);
const char *rt_tier_name(D3D12_RAYTRACING_TIER t);
void rt_print_env(const struct rt_env_info *e, FILE *f);
void rt_out_path(const struct rt_ctx *c, const char *stem, const char *ext, char *dst, size_t dst_sz);
int rt_write_ppm(const char *path, UINT w, UINT h, const UINT *rgba);
int rt_wait(struct rt_ctx *c, UINT64 val, const char *label);
int rt_alloc_list(struct rt_ctx *c, ID3D12CommandAllocator **alloc, ID3D12GraphicsCommandList4 **cl);
int rt_run_list(struct rt_ctx *c, ID3D12GraphicsCommandList4 *cl, const char *label);
int rt_buf(struct rt_ctx *c, const D3D12_HEAP_PROPERTIES *hp, UINT64 bytes, D3D12_RESOURCE_FLAGS flags,
	   D3D12_RESOURCE_STATES state, ID3D12Resource **out);
int rt_upload(struct rt_ctx *c, const void *data, UINT64 bytes, ID3D12Resource **out);
int rt_readback(struct rt_ctx *c, ID3D12Resource *src, D3D12_RESOURCE_STATES src_state, UINT64 bytes, void *dst);
void rt_uav_barrier(ID3D12GraphicsCommandList4 *cl, ID3D12Resource *res);
void rt_transition(ID3D12GraphicsCommandList4 *cl, ID3D12Resource *res, D3D12_RESOURCE_STATES before,
		   D3D12_RESOURCE_STATES after);
int rt_make_rs(struct rt_ctx *c, const D3D12_ROOT_PARAMETER *params, UINT count,
	       D3D12_ROOT_SIGNATURE_FLAGS flags, ID3D12RootSignature **out);
uint16_t rt_f32_to_f16(float f);
double rt_now_ms(void);

/* AS builders & AS/caps/vformat cases (d3d12rt_as.c) */
void rt_set_identity_3x4(FLOAT m[3][4]);
void rt_free_as(struct rt_as_buf *as);
int rt_build_blas_tri(struct rt_ctx *c, const float *verts, UINT vcount,
		      D3D12_RAYTRACING_GEOMETRY_FLAGS gflags,
		      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS bflags,
		      ID3D12Resource **vb_out, struct rt_as_buf *as_out);
int rt_build_tlas_1(struct rt_ctx *c, D3D12_GPU_VIRTUAL_ADDRESS blas_va,
		    UINT inst_id, UINT mask, UINT hit_contrib,
		    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS bflags,
		    ID3D12Resource **inst_out, struct rt_as_buf *as_out);
int rt_build_tlas_n(struct rt_ctx *c, const D3D12_RAYTRACING_INSTANCE_DESC *descs, UINT count,
		    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS bflags,
		    ID3D12Resource **inst_out, struct rt_as_buf *as_out);
int case_caps(struct rt_ctx *c);
int case_as_build(struct rt_ctx *c);
int case_as_update_compact(struct rt_ctx *c);
int case_rt_vformats(struct rt_ctx *c);

/* RayQuery cases (d3d12rt_rq.c) */
int rt_run_rq_root(struct rt_ctx *c, D3D12_GPU_VIRTUAL_ADDRESS tlas_va, UINT w, UINT h, UINT mask, UINT mode,
		   UINT *pixels_out);
int case_rq_cs(struct rt_ctx *c);
int case_rq_cs_table(struct rt_ctx *c);
int case_rq_ps(struct rt_ctx *c);

/* Raytracing pipeline cases (d3d12rt_pipe.c & d3d12rt_scene.c) */
#define RT_SBT_STRIDE 64u
int rt_make_global_rs(struct rt_ctx *c, ID3D12RootSignature **out);
int rt_fill_sbt(struct rt_ctx *c, ID3D12StateObjectProperties *props,
		const WCHAR *const *names, const void *const *local_data, UINT local_bytes,
		UINT count, ID3D12Resource **out_buf);
int rt_dispatch_rays(struct rt_ctx *c, ID3D12StateObject *so, ID3D12RootSignature *rs,
		     D3D12_GPU_VIRTUAL_ADDRESS tlas_va,
		     ID3D12Resource *rg_sbt, ID3D12Resource *ms_sbt, UINT ms_count,
		     ID3D12Resource *hg_sbt, UINT hg_count,
		     ID3D12Resource *call_sbt, UINT call_count,
		     UINT w, UINT h, UINT mask, UINT mode, const char *label, UINT *pixels_out);
int rt_build_basic_pso(struct rt_ctx *c, ID3D12RootSignature *rs,
		       ID3D12StateObject **so_out, ID3D12StateObjectProperties **props_out);
int rt_run_basic_trace(struct rt_ctx *c, D3D12_GPU_VIRTUAL_ADDRESS tlas_va, UINT w, UINT h, UINT mask,
		       UINT *pixels_out);
int case_rt_basic(struct rt_ctx *c);
int case_rt_anyhit(struct rt_ctx *c);
int case_rt_aabb(struct rt_ctx *c);
int case_rt_callable(struct rt_ctx *c);
int case_rt_local_rs(struct rt_ctx *c);
int case_rt_rec(struct rt_ctx *c, UINT depth);
int case_rt_recursion(struct rt_ctx *c);
int case_rt_instances(struct rt_ctx *c);
int case_rt_indirect(struct rt_ctx *c);

/* Game-stress correctness cases (d3d12rt_stress.c) */
int case_rt_many_hg(struct rt_ctx *c);
int case_rt_many_inst(struct rt_ctx *c);
int case_rt_tex_sample(struct rt_ctx *c);
int case_rt_async_multi(struct rt_ctx *c);
int case_rt_big_payload(struct rt_ctx *c);

/* Shared benchmark scene helpers & benchmark (d3d12rt_bench.c) */
#define RT_BENCH_SBT_STRIDE 64u

struct rt_bench_cb {
	float cam_pos[4], cam_right[4], cam_up[4], cam_fwd[4];
	float light_pos[4], light_col[4], dyn_offset[4];
	UINT width, height, frame_idx, static_tri_count;
};

struct rt_bench_mesh {
	float *verts;
	UINT *indices;
	UINT vcount, icount;
};

void rt_bench_mesh_free(struct rt_bench_mesh *m);
int rt_bench_build_static(UINT target_tris, struct rt_bench_mesh *m);
int rt_bench_build_dyn(struct rt_bench_mesh *m, float cx, float cy, float cz, float rad);
void rt_bench_fill_cb(struct rt_bench_cb *cb, UINT w, UINT h, UINT frame, UINT static_tris, float dyn_y);
int rt_bench_make_rs(struct rt_ctx *c, ID3D12RootSignature **out);
int rt_bench_fill_sbt(struct rt_ctx *c, ID3D12StateObjectProperties *props,
		      const WCHAR *const *names, UINT count, ID3D12Resource **out);
int rt_bench_upload_default(struct rt_ctx *c, const void *data, UINT64 bytes,
			    D3D12_RESOURCE_STATES final_state, ID3D12Resource **out);
void rt_bench_set_tri_geom(D3D12_RAYTRACING_GEOMETRY_DESC *g, ID3D12Resource *vb, UINT vc,
			   ID3D12Resource *ib, UINT ic);
int rt_bench_alloc_as(struct rt_ctx *c,
		      const D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS *in,
		      struct rt_as_buf *as);
int case_bench(struct rt_ctx *c, int argc, char **argv);

/* Windowed DXGI swap-chain benchmark (d3d12rt_win.c) */
int case_window(struct rt_ctx *c, int argc, char **argv);

/* Extra recursion & CPU-overhead benchmarks (d3d12rt_bench2.c) */
int case_bench_rec(struct rt_ctx *c, int argc, char **argv);
int case_bench_cpu(struct rt_ctx *c, int argc, char **argv);

/* UE4 RHI capability probe (d3d12rt_ue4.c) */
int case_ue4_rhi_check(struct rt_ctx *c);

/* Engine-style DXR correctness cases (d3d12rt_engine.c, d3d12rt_stream.c) */
extern const float rt_eng_quad[18];
UINT rt_eng_count_uniq(const UINT *px, UINT n);
void rt_eng_save_out(struct rt_ctx *c, const char *name, UINT w, UINT h,
		     const UINT *px, const char *summary);
int case_rt_add_mt(struct rt_ctx *c);
int case_rt_sbt_rewrite(struct rt_ctx *c);
int case_rt_stream_blas(struct rt_ctx *c);
int case_rt_tlas_rebuild(struct rt_ctx *c);
int case_rt_big_heap(struct rt_ctx *c);

/* Hybrid deferred DXR frame & soak test (d3d12rt_hybrid.c, d3d12rt_soak.c) */
struct rt_hybrid_state {
	struct rt_ctx *c;
	UINT w, h, out_w, out_h, mode;
	ID3D12Resource *vbs[5];
	UINT vcounts[5];
	struct rt_as_buf blas[5], tlas;
	ID3D12Resource *inst_buf;
	ID3D12Resource *g_pos, *g_norm, *g_alb, *depth_buf;
	ID3D12Resource *rt_sh, *rt_refl, *rt_ao, *out_buf;
	ID3D12Resource *gbuf_cb, *hyb_cb, *den_cb;
	ID3D12DescriptorHeap *rtv_heap, *dsv_heap, *srv_heap;
	UINT srv_inc, rtv_inc, heap_entries;
	ID3D12RootSignature *gbuf_rs, *rt_rs, *den_rs;
	ID3D12PipelineState *gbuf_pso, *den_pso;
	ID3D12StateObject *rt_so;
	ID3D12StateObjectProperties *rt_props;
	ID3D12Resource *rg_sh, *rg_rf, *rg_ao, *ms_sbt, *hg_sbt;
	ID3D12CommandAllocator *alloc;
	ID3D12GraphicsCommandList4 *cl;
};

int rt_hybrid_init(struct rt_ctx *c, UINT w, UINT h, UINT mode, UINT heap_entries,
		   struct rt_hybrid_state *st);
int rt_hybrid_run_frame(struct rt_hybrid_state *st, UINT frame_idx,
			D3D12_GPU_VIRTUAL_ADDRESS tlas_va, const char *label);
void rt_hybrid_free(struct rt_hybrid_state *st);
int case_rt_hybrid_frame(struct rt_ctx *c);
int case_soak(struct rt_ctx *c, int argc, char **argv);

/* Review-driven DXR cases (d3d12rt_review1.c, d3d12rt_review2.c, d3d12rt_review3.c) */
int rt_make_review_rs(struct rt_ctx *c, ID3D12RootSignature **out);
int case_rt_loops(struct rt_ctx *c);
int case_rt_sm66(struct rt_ctx *c);
int case_rt_call_nested(struct rt_ctx *c);
int case_rt_as_barrier(struct rt_ctx *c);
int case_rt_blas_pool(struct rt_ctx *c);
int case_rt_alias_mtq(struct rt_ctx *c);
int case_rt_many_hg_scale(struct rt_ctx *c);
int case_rt_indirect_nested(struct rt_ctx *c);
int case_rt_null_as(struct rt_ctx *c);

/* Records that change before a launch (d3d12rt_records.c) */
int case_rt_records(struct rt_ctx *c);

#endif
