// SPDX-License-Identifier: MIT
// DXMT records each AS operation in a dedicated compute pass. The header,
// repacked vertices and TLAS instances are all written on the GPU at replay.
#include "wm_kosm_enc_priv.h"
#include "wm_kosm_rt.h"

enum rt_kernel { RT_PREPARE, RT_REPACK, RT_SIZE, RT_CAPTURE, RT_COPY, RT_COUNT };

static uint32_t pipeline(enum rt_kernel kernel)
{
	static const char *names[] = {"ruxn_rt_prepare", "ruxn_rt_repack", "ruxn_rt_size",
				      "ruxn_rt_capture", "ruxn_rt_copy"};
	static uint32_t cache[RT_COUNT];
	if (cache[kernel])
		return cache[kernel];
	uint32_t fn = wm_kosm_helper_function(names[kernel]);
	if (!fn)
		return 0;
	struct kosm_create_compute_pipeline r = {
		.hdr = KOSM_HDR(KOSM_OP_CREATE_COMPUTE_PIPELINE, KOSM_WORDS(r), 0),
		.id = wm_kosm_alloc_id(false), .function = fn, .max_threads = 32,
	};
	if (!r.id || !wm_kosm_ring_write(&r, sizeof(r))) {
		wm_kosm_free_id(r.id);
		return 0;
	}
	return cache[kernel] = r.id;
}

static bool dispatch(struct wm_kosm_enc *e, enum rt_kernel kernel, const void *params,
		     uint32_t length, uint32_t count)
{
	uint32_t id = pipeline(kernel);
	uint64_t gpu;
	if (!id || !count || !wm_kosm_alloc_inline_bytes(e->cb, params, length, &gpu))
		return false;
	wm_kosm_stream_emit_obj(e->cb, KOSM_OP_S_COMPUTE_PIPELINE, id);
	wm_kosm_emit_set_addr(e, wm_kosm_cs_table(), 0, gpu);
	wm_kosm_emit_set_table(e, KOSM_OP_S_COMPUTE_TABLE, 0, wm_kosm_cs_table());
	struct kosm_s_dispatch *r = wm_kosm_stream_emit_fixed(e->cb, sizeof(*r));
	if (!r)
		return false;
	*r = (struct kosm_s_dispatch){
		.hdr = KOSM_HDR(KOSM_OP_S_DISPATCH, KOSM_WORDS(*r), 0),
		.grid = {count, 1, 1}, .local = {32, 1, 1},
	};
	return true;
}

static uint32_t instances(const struct wm_rt_storage *s)
{
	return s->type == KOSM_AS2_TOP ? s->count : 0;
}

static bool prepare(struct wm_kosm_enc *e, const struct wm_rt_storage *s,
		    const struct pvg_rt_command *cmd, bool copy)
{
	// RTParams in helpers/ruxn_dxr.metal. A BLAS needs only the header.
	uint32_t count = instances(s);
	struct {
		uint64_t dst, src, instances, token, resource_id, size;
		uint32_t type, count, pointers, copy;
	} p = {s->va, copy ? cmd->src : cmd->inputs.instances, cmd->scratch,
	       s->token, s->resource_id, s->size, s->type, count, cmd->inputs.pointers, copy};
	_Static_assert(sizeof(p) == 64, "RTParams");
	return dispatch(e, RT_PREPARE, &p, sizeof(p), count ? count : 1);
}

static bool repack(struct wm_kosm_enc *e, const struct pvg_rt_geometry *input,
		   const struct kosm_as_geometry *g)
{
	struct {
		uint64_t src, dst;
		uint32_t count, stride, bytes, pad;
	} p = {input->input, kosm_u64_get(g->input), input->vertices, (uint32_t)input->stride, g->stride, 0};
	_Static_assert(sizeof(p) == 32, "RTRepack");
	return dispatch(e, RT_REPACK, &p, sizeof(p), input->vertices);
}

static bool capture(struct wm_kosm_enc *e, uint64_t base, uint64_t offset, uint32_t i,
		    const struct pvg_rt_geometry *in, uint32_t primitives)
{
	uint32_t count = primitives * (in->boxes ? 1u : 3u);
	struct {
		uint64_t base, desc, payload, src, indices, transform;
		uint32_t count, stride, bytes, dst_stride, format, index_bytes, flags, vertices;
	} p = {
		base, sizeof(struct kosm_as_header) + (uint64_t)WM_RT_DESC_BYTES * i, offset,
		in->input, in->indices, count ? in->transform : 0, count, (uint32_t)in->stride,
		in->boxes ? 24 : wm_rt_format(in->format).size, wm_rt_capture_stride(in), in->format,
		in->index_format == PVG_RT_R32_UINT ? 4u : in->index_format == PVG_RT_R16_UINT ? 2u : 0u,
		in->flags, in->vertices,
	};
	_Static_assert(sizeof(p) == 80, "RTCapture");
	return dispatch(e, RT_CAPTURE, &p, sizeof(p), count ? count : 1);
}

static bool copy_bytes(struct wm_kosm_enc *e, uint64_t dst, uint64_t src, uint64_t bytes)
{
	uint64_t p[] = {dst, src, bytes / 8};
	return !bytes || (!(bytes & 7) && p[2] <= UINT32_MAX && dispatch(e, RT_COPY, p, sizeof(p), (uint32_t)p[2]));
}

static bool build(struct wm_kosm_enc *e, const struct pvg_rt_command *cmd)
{
	const struct pvg_rt_inputs *in = &cmd->inputs;
	struct wm_rt_plan plan;
	uint64_t sizes[3];
	bool update = (in->flags & PVG_RT_PERFORM_UPDATE) != 0;
	struct wm_rt_storage *src = update ? wm_rt_lookup(cmd->src_buffer, cmd->src) : NULL;
	if (!wm_rt_query(in, &plan, sizes))
		return false;
	if (update && (!src || src->type != plan.type || src->flags != plan.flags ||
		       src->count != plan.count || !(src->flags & KOSM_AS2_ALLOW_UPDATE)))
		return false;
	uint32_t cost = !in->top && in->count ? in->count : 1;
	if (cost > KOSM_AS2_COMMIT_GEOMETRIES_MOST - e->cb->as_geometries)
		return false;

	struct kosm_ref ref = {0};
	struct kosm_as_geometry *g = NULL;
	if (!in->top && in->count) {
		g = wm_kosm_alloc_geometry(e->cb, in->count * sizeof(*g), &ref);
		if (!g)
			return false;
	}
	if (!wm_rt_plan(wm_rt_caps(), in, g, false, cmd->scratch, &plan))
		return false;
	uint64_t scratch = sizes[update ? 2 : 1];
	if (scratch && (scratch > UINT64_MAX - plan.preparation ||
			!wm_rt_range(cmd->scratch, plan.preparation + scratch, KOSM_AS2_SCRATCH_ALIGN)))
		return false;
	uint64_t size = update ? src->size : sizes[0] > plan.header ? sizes[0] : plan.header;
	if (size < plan.header)
		return false;
	struct wm_rt_storage *dst = wm_rt_allocate(cmd->dst_buffer, cmd->dst, size, plan.type, false);
	if (!dst)
		return false;
	dst->flags = plan.flags;
	dst->count = plan.count;
	dst->retained = plan.header;
	// An in-place BLAS refit preserves the header's token, resource ID,
	// size and type. Unlike a TLAS, it has no instance data to translate.
	bool write_header = in->top || dst != src;
	if (write_header && !prepare(e, dst, cmd, false))
		return false;
	uint64_t offset = sizeof(struct kosm_as_header) + (uint64_t)WM_RT_DESC_BYTES * in->count;
	for (uint32_t i = 0; g && i < in->count; i++) {
		const struct pvg_rt_geometry *input = &in->geometries[i];
		if (!capture(e, cmd->dst, offset, i, input, g[i].primitives))
			return false;
		offset += wm_rt_capture_bytes(input, g[i].primitives);
		if (g[i].primitives && kosm_u64_get(g[i].input) != in->geometries[i].input &&
		    !repack(e, &in->geometries[i], &g[i]))
			return false;
	}
	if (write_header || plan.preparation || g)
		wm_kosm_emit_barrier(e->cb, KOSM_BARRIER_ENCODER_STAGES, KOSM_MTL_STAGE_DISPATCH, KOSM_MTL_STAGE_AS);
	struct kosm_s_build_as2 *r = wm_kosm_stream_emit_fixed(e->cb, sizeof(*r));
	if (!r)
		return false;
	*r = (struct kosm_s_build_as2){
		.hdr = KOSM_HDR(KOSM_OP_S_BUILD_AS2, KOSM_WORDS(*r), update ? KOSM_AS2_UPDATE : KOSM_AS2_BUILD),
		.dst = dst->id, .src = src ? src->id : 0, .type = plan.type, .flags = plan.flags,
		.count = plan.count, .geometries = ref,
		.instances = kosm_u64_make(in->top && in->count ? cmd->scratch : 0),
		.scratch = kosm_u64_make(scratch ? cmd->scratch + plan.preparation : 0),
		.scratch_bytes = kosm_u64_make(scratch),
	};
	e->cb->as_geometries += cost;
	return true;
}

static bool copy_structure(struct wm_kosm_enc *e, const struct pvg_rt_command *cmd)
{
	struct wm_rt_storage *src = wm_rt_lookup(cmd->src_buffer, cmd->src);
	bool compact = cmd->operation == PVG_RT_COMPACT;
	if (!src || cmd->src == cmd->dst || (compact && !(src->flags & KOSM_AS2_ALLOW_COMPACTION)))
		return false;
	struct wm_rt_storage *dst = wm_rt_allocate(cmd->dst_buffer, cmd->dst, src->size, src->type, compact);
	if (!dst || dst->size < src->retained)
		return false;
	dst->retained = src->retained;
	if (src->type == KOSM_AS2_BOTTOM && !copy_bytes(e, cmd->dst + 64, cmd->src + 64, src->retained - 64))
		return false;
	dst->flags = src->flags;
	dst->count = src->count;
	if (!prepare(e, dst, cmd, true))
		return false;
	struct kosm_s_copy_as *r = wm_kosm_stream_emit_fixed(e->cb, sizeof(*r));
	if (!r)
		return false;
	*r = (struct kosm_s_copy_as){
		.hdr = KOSM_HDR(KOSM_OP_S_COPY_AS, KOSM_WORDS(*r), compact ? KOSM_AS2_COMPACT : KOSM_AS2_CLONE),
		.src = src->id, .dst = dst->id,
	};
	return true;
}

static bool postbuild(struct wm_kosm_enc *e, const struct pvg_rt_command *cmd)
{
	struct wm_rt_storage *src = wm_rt_lookup(cmd->src_buffer, cmd->src);
	bool current = cmd->operation == PVG_RT_CURRENT_SIZE;
	if (!src || !wm_rt_range(cmd->dst, 8, 8))
		return false;
	if (!current) {
		if (!(src->flags & KOSM_AS2_ALLOW_COMPACTION))
			return false;
		struct kosm_s_write_as_size *r = wm_kosm_stream_emit_fixed(e->cb, sizeof(*r));
		if (!r)
			return false;
		*r = (struct kosm_s_write_as_size){
			.hdr = KOSM_HDR(KOSM_OP_S_WRITE_AS_SIZE, KOSM_WORDS(*r), 0),
			.id = src->id, .dst = kosm_u64_make(cmd->dst),
		};
		wm_kosm_emit_barrier(e->cb, KOSM_BARRIER_ENCODER_STAGES, KOSM_MTL_STAGE_AS, KOSM_MTL_STAGE_DISPATCH);
	}
	uint64_t minimum = src->retained;
	uint64_t params[] = {cmd->dst, current && src->size > minimum ? src->size : minimum, current};
	return dispatch(e, RT_SIZE, params, sizeof(params), 1);
}

void wm_rt_encode(struct wm_kosm_enc *e, const struct pvg_rt_command *cmd)
{
	struct wm_kosm_cb *cb = e->cb;
	bool ok = false;

	EnterCriticalSection(&lock);
	if (!wm_rt_caps())
		goto done;
	// AS work has its own stage. The helper expands it to include the
	// dispatch and blit stages it uses for validation and compacted sizes.
	wm_kosm_emit_barrier(cb, KOSM_BARRIER_QUEUE_STAGES, KOSM_MTL_STAGE_ALL, KOSM_MTL_STAGE_AS);
	switch (cmd->operation) {
	case PVG_RT_BUILD:
		ok = build(e, cmd);
		break;
	case PVG_RT_CLONE:
	case PVG_RT_COMPACT:
		ok = copy_structure(e, cmd);
		break;
	case PVG_RT_COMPACTED_SIZE:
	case PVG_RT_CURRENT_SIZE:
		ok = postbuild(e, cmd);
		break;
	}
	if (ok) {
		cb->has_as = true;
		cb->pending_for_compute |= KOSM_MTL_STAGE_AS;
		cb->pending_for_render |= KOSM_MTL_STAGE_AS;
		e->sub_ops++;
		e->has_pipeline = false;
	}
done:
	LeaveCriticalSection(&lock);
	if (!ok)
		wm_kosm_fail_cb(cb, "invalid or unsupported RT v2 operation");
}
