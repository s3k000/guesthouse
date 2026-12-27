// SPDX-License-Identifier: MIT
// Has the GPU stopped finishing this process's commits? Pure logic, shared by
// wm_kosm.c and tests/stall_test.c.
//
// macOS ends an endless compute job neither with an error nor after a time,
// so the driver has to notice by itself. The clock starts when a commit is the
// oldest unfinished one: at its own commit, or when the one before it ended.

#ifndef WM_KOSM_STALL_H
#define WM_KOSM_STALL_H

#include <stdbool.h>
#include <stdint.h>

#define WM_STALL_LIMIT_MS	10000u
// The Mac may still build a pipeline the commit needs. That is slow, not hung.
#define WM_STALL_PREPARE_FACTOR	6u
// A longer pause between two looks means that the machine slept.
#define WM_STALL_LOOK_MS	2000u

struct wm_stall {
	bool waiting, held;
	uint64_t looked_ms, completed, consumed;
	uint32_t idle_ms, held_ms;
};

// One look at the queue. commit_end is where the oldest unfinished commit ends
// in the ring, consumed how far the Mac has encoded it. True: give up.
static inline bool wm_stall_look(struct wm_stall *s, uint64_t now_ms, uint64_t completed, uint64_t last_commit,
				 uint64_t consumed, uint64_t commit_end, uint32_t limit_ms)
{
	uint64_t gap = now_ms - s->looked_ms;
	bool moved = !s->waiting || completed != s->completed;

	s->looked_ms = now_ms;
	s->waiting = completed < last_commit;
	if (!s->waiting || moved) {
		s->completed = completed;
		s->consumed = consumed;
		s->idle_ms = s->held_ms = 0;
		s->held = false;
		return false;
	}
	if (gap > WM_STALL_LOOK_MS)
		gap = 0;
	if (consumed < commit_end) {
		s->held_ms = consumed != s->consumed ? 0 : s->held_ms + (uint32_t)gap;
		s->consumed = consumed;
		s->held = true;
		return s->held_ms / WM_STALL_PREPARE_FACTOR >= limit_ms;
	}
	if (s->held) {	// encoded since the last look, so only now on the GPU
		s->held = false;
		return false;
	}
	s->idle_ms += (uint32_t)gap;
	return s->idle_ms >= limit_ms;
}

#endif
