// SPDX-License-Identifier: MIT
// Has the GPU stopped finishing this process's commits? Pure logic, shared by
// wm_kosm.c and tests/stall_test.c.
//
// macOS ends an endless compute job neither with an error nor after a time,
// so the driver has to notice by itself. The clock runs for the oldest
// unfinished commit, and only while the GPU may be working on it:
//  - not before the Mac has encoded it. It may still build a pipeline, which
//    can take a minute. A helper that is gone shows in the context's state;
//  - not for the waits in front of it, for another program or the CPU. The
//    guest does not see when such a wait ends, but Metal lets go of each after
//    4 s and runs what is behind it (measured), so each adds a little more.

#ifndef WM_KOSM_STALL_H
#define WM_KOSM_STALL_H

#include <stdbool.h>
#include <stdint.h>

#define WM_STALL_LIMIT_MS	10000u
#define WM_STALL_WAIT_MS	5000u	// for each wait in front of a commit
// A longer pause between two looks means that the machine slept.
#define WM_STALL_LOOK_MS	2000u

// What is known of the latest commits, by number. With more than this in
// flight the oldest one's place holds a later one, which only makes the clock
// start later.
#define WM_COMMITS		512u

struct wm_commits {
	uint64_t ends[WM_COMMITS];	// in the ring, or all ones until it is written
	uint32_t waits[WM_COMMITS];	// before it, since the last commit
};

// Before the number is given out: writing the commit may itself have to wait
// for the ring, and the clock is looked at there.
static inline void wm_commit_begin(struct wm_commits *c, uint64_t no, uint32_t waits)
{
	__atomic_store_n(&c->ends[no % WM_COMMITS], UINT64_MAX, __ATOMIC_RELEASE);
	__atomic_store_n(&c->waits[no % WM_COMMITS], waits, __ATOMIC_RELEASE);
}

static inline void wm_commit_written(struct wm_commits *c, uint64_t no, uint64_t end)
{
	__atomic_store_n(&c->ends[no % WM_COMMITS], end, __ATOMIC_RELEASE);
}

struct wm_stall {
	bool waiting, held;
	uint64_t looked_ms, completed;
	uint64_t idle_ms;
};

// One look at the queue. consumed: how far the Mac has encoded the ring. True:
// give up.
static inline bool wm_stall_look(struct wm_stall *s, uint64_t now_ms, uint64_t completed, uint64_t last_commit,
				 uint64_t consumed, const struct wm_commits *c, uint32_t limit_ms)
{
	uint64_t gap = now_ms - s->looked_ms;
	bool moved = !s->waiting || completed != s->completed;
	uint64_t end = __atomic_load_n(&c->ends[(completed + 1) % WM_COMMITS], __ATOMIC_ACQUIRE);
	uint32_t waits = __atomic_load_n(&c->waits[(completed + 1) % WM_COMMITS], __ATOMIC_ACQUIRE);

	s->looked_ms = now_ms;
	s->waiting = completed < last_commit;
	if (!s->waiting || moved || consumed < end) {
		s->completed = completed;
		s->idle_ms = 0;
		s->held = s->waiting && consumed < end;
		return false;
	}
	if (s->held) {	// encoded since the last look, so only now on the GPU
		s->held = false;
		return false;
	}
	s->idle_ms += gap > WM_STALL_LOOK_MS ? 0 : gap;
	return s->idle_ms >= limit_ms + (uint64_t)waits * WM_STALL_WAIT_MS;
}

#endif
