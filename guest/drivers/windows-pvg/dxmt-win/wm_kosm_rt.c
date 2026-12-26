// SPDX-License-Identifier: MIT
// RT v2 storage and size queries. No access to application buffer contents.
// The context lock serializes ring writes, cache changes and buffer teardown.
#include "wm_kosm_enc_priv.h"
#include "wm_kosm_rt.h"

const struct kosm_rt_caps *wm_rt_caps(void)
{
	const struct kosm_device_page *page = wm_kosm_device_page();
	if (!page || !(page->caps.features2 & KOSM_FEATURE2_RT_V2))
		return NULL;
	const struct kosm_rt_caps *rt = (const void *)((const uint8_t *)page + KOSM_RT_CAPS_OFFSET);
	return rt->bytes >= sizeof(*rt) && !rt->flags ? rt : NULL;
}

static bool value(uint32_t slot, uint32_t serial, uint64_t *result)
{
	uint32_t status;
	return wm_kosm_wait_value(slot, serial, result, &status) && !status;
}

// Cache exact shapes, including all flags and strides. Address changes never
// affect the key. Keep space bounded independently of an application's BLAS.
#define RT_CACHE_ENTRIES 256u
#define RT_CACHE_GEOMETRIES 8u
struct rt_cached_sizes {
	uint32_t type, flags, count;
	struct kosm_as_geometry g[RT_CACHE_GEOMETRIES];
	uint64_t sizes[3];
};

static struct rt_cached_sizes sizes_cache[RT_CACHE_ENTRIES];

static struct rt_cached_sizes *cache_slot(const struct wm_rt_plan *plan,
					  const struct kosm_as_geometry *g, uint32_t bytes)
{
	uint32_t h = (plan->type * 31 + plan->flags) * 31 + plan->count;
	// Hash only the shape fields, compare everything on lookup.
	for (uint32_t i = 0; i < bytes / sizeof(*g); i++) {
		h = (h * 31 + g[i].primitives) * 31 + g[i].vertex_format;
		h = (h * 31 + g[i].stride) * 31 + g[i].flags;
	}
	return &sizes_cache[(h * 2654435761u) >> 24];
}

static bool query_sizes(const struct wm_rt_plan *p, const struct kosm_as_geometry *g,
			uint32_t bytes, uint64_t sizes[3])
{
	struct kosm_query_as_sizes2 r = {
		.hdr = KOSM_HDR(KOSM_OP_QUERY_AS_SIZES2, KOSM_WORDS(r), 0),
		.type = p->type, .flags = p->flags, .count = p->count,
	};
	struct wm_kosm_slab *slab = NULL;
	uint32_t len = 0;
	uint64_t gpu;
	void *mapped;
	bool ok = false;

	if (bytes) {
		if (!wm_kosm_shared_alloc(bytes, 4, false, &slab, &r.geometries.region,
					  &r.geometries.offset, &len, &gpu, &mapped))
			return false;
		memcpy(mapped, g, bytes);
	}
	for (unsigned i = 0; i < 3; i++)
		if (!(r.slot[i] = wm_kosm_alloc_id(true)))
			goto done;
	r.serial = wm_kosm_next_serial();
	if (!wm_kosm_ring_write(&r, sizeof(r)))
		goto done;
	ok = true;
	// A zero update scratch size is a valid result, including with ALLOW_UPDATE.
	for (unsigned i = 0; i < 3; i++)
		ok &= value(r.slot[i], r.serial, &sizes[i]);
done:
	for (unsigned i = 0; i < 3; i++)
		wm_kosm_free_id(r.slot[i]);
	if (slab)
		wm_kosm_shared_free_deferred(slab, r.geometries.offset, len, wm_kosm_last_commit());
	return ok;
}

bool wm_rt_query(const struct pvg_rt_inputs *in, struct wm_rt_plan *plan, uint64_t sizes[3])
{
	const struct kosm_rt_caps *caps = wm_rt_caps();
	struct kosm_as_geometry local[RT_CACHE_GEOMETRIES], *g = local;
	if (!caps || !in || (!in->top && in->count > PVG_RT_MAX_GEOMETRIES))
		return false;
	uint32_t bytes = in->top ? 0 : in->count * sizeof(*g);
	if (bytes > sizeof(local) && !(g = malloc(bytes)))
		return false;
	bool ok = wm_rt_plan(caps, in, g, true, 0, plan);
	if (ok) {
		struct rt_cached_sizes *entry = bytes <= sizeof(local) ? cache_slot(plan, g, bytes) : NULL;
		if (entry && entry->type == plan->type && entry->flags == plan->flags &&
		    entry->count == plan->count && !memcmp(entry->g, g, bytes)) {
			memcpy(sizes, entry->sizes, sizeof(entry->sizes));
		} else {
			ok = query_sizes(plan, g, bytes, sizes);
			if (ok && entry) {
				entry->type = plan->type;
				entry->flags = plan->flags;
				entry->count = plan->count;
				memcpy(entry->g, g, bytes);
				memcpy(entry->sizes, sizes, sizeof(entry->sizes));
			}
		}
	}
	if (g != local)
		free(g);
	return ok;
}

WINEMETAL_API bool RuxnKosmQueryAs2(const struct pvg_rt_inputs *in, struct pvg_rt_sizes *out)
{
	struct wm_rt_plan plan;
	uint64_t sizes[3];
	if (!out)
		return false;
	memset(out, 0, sizeof(*out));
	EnterCriticalSection(&lock);
	bool ok = wm_rt_query(in, &plan, sizes) && wm_rt_sizes(&plan, sizes, out);
	LeaveCriticalSection(&lock);
	return ok;
}

#define RT_BUCKETS 4096u
static struct wm_rt_storage *buckets[RT_BUCKETS];

static struct wm_rt_storage **bucket(uint64_t va)
{
	return &buckets[((va >> 8) ^ (va >> 16) ^ (va >> 28)) & (RT_BUCKETS - 1)];
}

static void unlink_storage(struct wm_rt_storage *s, uint64_t after)
{
	struct wm_rt_storage **link = bucket(s->va);
	while (*link && *link != s)
		link = &(*link)->bucket_next;
	if (*link)
		*link = s->bucket_next;
	wm_kosm_defer_id_destroy(s->id, after);
	free(s);
}

void wm_rt_free_buffer(struct wm_kosm_obj *k, uint64_t after)
{
	while (k->structures) {
		struct wm_rt_storage *s = k->structures;
		k->structures = s->next;
		unlink_storage(s, after);
	}
}

struct wm_rt_storage *wm_rt_lookup(obj_handle_t buffer, uint64_t va)
{
	for (struct wm_rt_storage *s = *bucket(va); s; s = s->bucket_next)
		if (s->va == va && s->buffer == buffer)
			return s;
	return NULL;
}

static bool create_storage(struct wm_rt_storage *s)
{
	struct kosm_create_as2 r = {
		.hdr = KOSM_HDR(KOSM_OP_CREATE_AS2, KOSM_WORDS(r), 0),
		.id = wm_kosm_alloc_id(true), .serial = wm_kosm_next_serial(),
		.size = kosm_u64_make(s->size), .type = s->type,
	};
	r.token_slot = wm_kosm_alloc_id(true);
	if (!r.id || !r.token_slot || !wm_kosm_ring_write(&r, sizeof(r))) {
		wm_kosm_free_id(r.id);
		wm_kosm_free_id(r.token_slot);
		return false;
	}
	bool ok = value(r.id, r.serial, &s->resource_id);
	ok &= value(r.token_slot, r.serial, &s->token);
	wm_kosm_free_id(r.token_slot);
	if (!ok || !s->resource_id || !s->token) {
		// Even a budget failure reserves an empty id on the helper.
		wm_kosm_defer_id_destroy(r.id, wm_kosm_last_commit());
		return false;
	}
	s->id = r.id;
	return true;
}

struct wm_rt_storage *wm_rt_allocate(obj_handle_t buffer, uint64_t va, uint64_t size,
				    uint32_t type, bool compact)
{
	struct object *o = get(buffer, K_BUFFER);
	if (!o || o->u.kosm.subkind != WK_BUFFER || !wm_rt_range(va, size, 256))
		return NULL;
	struct wm_kosm_obj *k = &o->u.kosm;
	uint64_t offset = va - k->gpu_address;
	if (offset >= k->size)
		return NULL;
	// A COMPACT destination may be smaller. The host checks it against its
	// own completed size query, without a guest wait or CPU read of the GPU.
	if (compact && k->size - offset < size)
		size = k->size - offset;
	if (!size || size > k->size - offset || size > wm_rt_caps()->max_as_bytes)
		return NULL;
	struct wm_rt_storage *previous = wm_rt_lookup(buffer, va);
	if (previous && previous->type == type && previous->size == size)
		return previous;

	struct wm_rt_storage *s = calloc(1, sizeof(*s));
	if (!s)
		return NULL;
	s->va = va;
	s->buffer = buffer;
	s->size = size;
	s->type = type;
	if (!create_storage(s)) {
		free(s);
		return NULL;
	}
	if (previous) {
		struct wm_rt_storage **link = &k->structures;
		while (*link != previous)
			link = &(*link)->next;
		*link = previous->next;
		unlink_storage(previous, wm_kosm_destroy_commit_no());
	}
	s->next = k->structures;
	k->structures = s;
	s->bucket_next = *bucket(va);
	*bucket(va) = s;
	return s;
}
