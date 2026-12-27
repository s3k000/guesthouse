// SPDX-License-Identifier: MIT
// When the driver gives up on a GPU that finishes nothing.
// From dxmt-win, run:
//   cc -std=c11 -Wall -Wextra -Werror -I. tests/stall_test.c -o /tmp/stall-test && /tmp/stall-test
#include <assert.h>
#include <stdio.h>

#include "wm_kosm_stall.h"

struct gpu {
	uint64_t now, completed, last, consumed, end;
};

// Looks every 500 ms. The time until it gives up, or 0 within `most` ms.
static uint64_t run(struct wm_stall *s, struct gpu *g, uint64_t most)
{
	for (uint64_t t = 0; t <= most; t += 500, g->now += 500)
		if (wm_stall_look(s, g->now, g->completed, g->last, g->consumed, g->end, WM_STALL_LIMIT_MS))
			return t;
	return 0;
}

int main(void)
{
	struct wm_stall s = {0};
	struct gpu g = {.now = 5000000};

	// Nothing handed over: never, however long.
	assert(!run(&s, &g, 100000));
	// An endless job: 10 s after its commit.
	g.last = 1;
	assert(run(&s, &g, 60000) == 10000);

	// The clock of a commit behind a long one starts when that one ends.
	s = (struct wm_stall){0};
	g = (struct gpu){.now = 1000, .last = 2};
	assert(!run(&s, &g, 9000));
	g.completed = 1;
	assert(!run(&s, &g, 9000));
	g.completed = 2;
	assert(!run(&s, &g, 50000));
	// The queue stood idle for long before the next commit.
	g.last = 3;
	assert(run(&s, &g, 60000) == 10000);

	// Many short commits, never idle: no reason to stop.
	s = (struct wm_stall){0};
	g = (struct gpu){.now = 1000, .last = 3};
	for (int i = 0; i < 200; i++) {
		assert(!run(&s, &g, 1000));
		g.completed++;
		g.last++;
	}

	// Still being prepared on the Mac: 60 s. Any step forward starts anew.
	s = (struct wm_stall){0};
	g = (struct gpu){.now = 1000, .last = 1, .consumed = 100, .end = 200};
	assert(!run(&s, &g, 50000));
	g.consumed = 150;
	assert(run(&s, &g, 90000) == 60000);
	// Prepared at last, then endless.
	s = (struct wm_stall){0};
	g = (struct gpu){.now = 1000, .last = 1, .consumed = 100, .end = 200};
	assert(!run(&s, &g, 40000));
	g.consumed = 200;
	assert(run(&s, &g, 60000) == 10000);
	// Later commits being encoded do not help the one that hangs.
	s = (struct wm_stall){0};
	g = (struct gpu){.now = 1000, .last = 9, .consumed = 200, .end = 200};
	for (int i = 0; i < 20; i++) {
		assert(!wm_stall_look(&s, g.now, 0, 9, g.consumed, 200, WM_STALL_LIMIT_MS));
		g.now += 500;
		g.consumed += 50;
	}
	assert(wm_stall_look(&s, g.now, 0, 9, g.consumed, 200, WM_STALL_LIMIT_MS));

	// The machine sleeps for an hour in the middle of a job.
	s = (struct wm_stall){0};
	g = (struct gpu){.now = 1000, .last = 1};
	assert(!run(&s, &g, 3000));
	g.now += 3600000;
	assert(!run(&s, &g, 5000));

	// A lower limit, as a test with a job that does end would use.
	s = (struct wm_stall){0};
	wm_stall_look(&s, 0, 0, 1, 0, 0, 1000);
	assert(!wm_stall_look(&s, 900, 0, 1, 0, 0, 1000));
	assert(wm_stall_look(&s, 1000, 0, 1, 0, 0, 1000));
	printf("stall_test: PASS\n");
	return 0;
}
