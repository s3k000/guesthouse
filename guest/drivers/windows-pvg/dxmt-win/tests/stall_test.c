// SPDX-License-Identifier: MIT
// When the driver gives up on a GPU that finishes nothing.
// From dxmt-win, run:
//   cc -std=c11 -Wall -Wextra -Werror -I. tests/stall_test.c -o /tmp/stall-test && /tmp/stall-test
#include <assert.h>
#include <stdio.h>

#include "wm_kosm_stall.h"

struct gpu {
	uint64_t now, completed, last, consumed;
};

static struct wm_commits commits;
static struct wm_stall stall;

static struct gpu fresh(void)
{
	commits = (struct wm_commits){0};
	stall = (struct wm_stall){0};
	return (struct gpu){.now = 5000000};
}

// As wm_kosm.c: the number first, then the record, which ends at `end`.
static void commit(struct gpu *g, uint32_t waits, uint64_t end)
{
	wm_commit_begin(&commits, g->last + 1, waits);
	g->last++;
	wm_commit_written(&commits, g->last, end);
}

static bool look(struct gpu *g)
{
	return wm_stall_look(&stall, g->now, g->completed, g->last, g->consumed, &commits, WM_STALL_LIMIT_MS);
}

// Looks every 500 ms. The time until it gives up, or 0 within `most` ms.
static uint64_t run(struct gpu *g, uint64_t most)
{
	for (uint64_t t = 0; t <= most; t += 500, g->now += 500)
		if (look(g))
			return t;
	return 0;
}

int main(void)
{
	struct gpu g = fresh();

	// Nothing handed over: never, however long.
	assert(!run(&g, 100000));
	// An endless job: 10 s after its commit.
	g.consumed = 100;
	commit(&g, 0, 100);
	assert(run(&g, 60000) == 10000);

	// The clock of a commit behind a long one starts when that one ends.
	g = fresh();
	g.consumed = 200;
	commit(&g, 0, 100);
	commit(&g, 0, 200);
	assert(!run(&g, 9000));
	g.completed = 1;
	assert(!run(&g, 9000));
	g.completed = 2;
	assert(!run(&g, 50000));
	// The queue stood idle for long before the next commit.
	g.consumed = 300;
	commit(&g, 0, 300);
	assert(run(&g, 60000) == 10000);

	// Many short commits, never idle: no reason to stop.
	g = fresh();
	g.consumed = 1u << 30;
	commit(&g, 0, 10);
	for (unsigned i = 0; i < 2000; i++) {
		commit(&g, 0, 20 + i);
		assert(!run(&g, 1000));
		g.completed++;
	}

	// The Mac builds a pipeline for ten minutes. That is no time of the GPU.
	g = fresh();
	g.consumed = 100;
	commit(&g, 0, 200);
	assert(!run(&g, 600000));
	// Encoded at last, then endless.
	g.consumed = 200;
	assert(run(&g, 60000) == 10000);
	// Later commits being encoded do not help the one that hangs.
	g = fresh();
	g.consumed = 200;
	commit(&g, 0, 200);
	for (int i = 0; i < 20; i++) {
		commit(&g, 0, 300 + 50 * i);
		assert(!look(&g));
		g.now += 500;
		g.consumed += 50;
	}
	assert(look(&g));

	// The number is given out and its record waits for room in a full ring,
	// behind that pipeline. An older commit's end is in the same place.
	for (uint64_t start = 0; start <= WM_COMMITS; start += WM_COMMITS) {
		g = fresh();
		for (uint64_t i = 0; i < start; i++)
			commit(&g, 0, 10);
		g.completed = g.last;
		g.consumed = 5000;
		wm_commit_begin(&commits, g.last + 1, 0);
		g.last++;
		assert(!run(&g, 60000));
		wm_commit_written(&commits, g.last, 6000);
		assert(!run(&g, 60000));
		g.consumed = 6000;
		assert(run(&g, 60000) == 10000);
	}

	// Waits for another program or the CPU: each takes 4 s of its own at most,
	// also when a thread that should signal stands in a debugger.
	g = fresh();
	g.consumed = 100;
	commit(&g, 1, 100);
	assert(run(&g, 60000) == 15000);
	g = fresh();
	g.consumed = 100;
	commit(&g, 3, 100);
	assert(!run(&g, 21000));	// 12 s of waits, 9 s of work
	// They count for the commit they stand in front of alone.
	g = fresh();
	g.consumed = 200;
	commit(&g, 9, 100);
	commit(&g, 0, 200);
	assert(!run(&g, 40000));
	g.completed = 1;
	assert(run(&g, 60000) == 10000);

	// The machine sleeps for an hour in the middle of a job.
	g = fresh();
	g.consumed = 100;
	commit(&g, 0, 100);
	assert(!run(&g, 3000));
	g.now += 3600000;
	assert(!run(&g, 5000));

	// A lower limit, as a test with a job that does end would use.
	g = fresh();
	commit(&g, 0, 0);
	assert(!wm_stall_look(&stall, 0, 0, 1, 0, &commits, 1000));
	assert(!wm_stall_look(&stall, 900, 0, 1, 0, &commits, 1000));
	assert(wm_stall_look(&stall, 1000, 0, 1, 0, &commits, 1000));
	printf("stall_test: PASS\n");
	return 0;
}
