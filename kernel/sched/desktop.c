// SPDX-License-Identifier: GPL-2.0
/*
 * The desktop governor: the Multiple Queue Skiplist Scheduler (MuQSS) by
 * Con Kolivas, as a scheduling class for SCHED_{NORMAL,BATCH,IDLE} tasks.
 *
 * Each CPU queues its runnable tasks in a skip list ordered by virtual
 * deadline. A task's deadline is set, when its time slice runs out, to the
 * current time plus an offset that grows with its nice value; every nice
 * level gets the same time slice, and the CPU is shared out by how far
 * ahead the deadlines are. A CPU picks the earliest deadline it can find,
 * looking at the other CPUs' queues as well as its own, which takes the
 * place of a periodic load balancer.
 *
 * Unlike MuQSS, it is one class among the others: real-time and deadline
 * tasks stay in their own classes, and runqueues are not shared between
 * CPUs.
 *
 * Until it is a governor, no task is ever in this class.
 */
#include "sched.h"

static struct task_struct *pick_task_desktop(struct rq *rq, struct rq_flags *rf)
{
	return NULL;
}

DEFINE_SCHED_CLASS(desktop) = {
	.pick_task		= pick_task_desktop,
};
