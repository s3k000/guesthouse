// SPDX-License-Identifier: MIT
#pragma once
#include "wm_kosm_rt_plan.h"

// Protected by the context lock. A buffer may hold many AS at different VAs.
// The GPU-visible header is written by a dispatch for every build and copy.
struct wm_rt_storage {
	struct wm_rt_storage *next, *bucket_next;
	uint64_t buffer, va, size, token, resource_id, retained;
	uint32_t id, type, flags, count;
};

const struct kosm_rt_caps *wm_rt_caps(void);
bool wm_rt_query(const struct pvg_rt_inputs *in, struct wm_rt_plan *plan, uint64_t sizes[3]);
struct wm_rt_storage *wm_rt_lookup(obj_handle_t buffer, uint64_t va);
struct wm_rt_storage *wm_rt_allocate(obj_handle_t buffer, uint64_t va, uint64_t size,
				    uint32_t type, bool compact);
void wm_rt_encode(struct wm_kosm_enc *e, const struct pvg_rt_command *cmd);
