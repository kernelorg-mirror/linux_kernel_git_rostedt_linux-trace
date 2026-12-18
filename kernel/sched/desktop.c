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

/*
 * The time slice every task gets, whatever its nice value, in ms. Tasks of
 * the same nice value take turns at this interval.
 */
static unsigned int desktop_rr_interval = 6;

/*
 * How far ahead a task's deadline is set, relative to nice -20, in 128ths:
 * each nice level is 10% further than the one below. A task gets a new
 * deadline, that far from now, each time its slice runs out. So while a
 * task with offset d waits for its deadline, one with the shorter offset
 * d0 runs about (d - d0) / slice slices: nice 5 gets about a fifth of
 * what nice 0 gets, and nice 19 about 3%.
 */
static const unsigned int desktop_prio_ratios[NICE_WIDTH] = {
	  128,   140,   154,   169,   185,   203,   223,   245,
	  269,   295,   324,   356,   391,   430,   473,   520,
	  572,   629,   691,   760,   836,   919,  1010,  1111,
	 1222,  1344,  1478,  1625,  1787,  1965,  2161,  2377,
	 2614,  2875,  3162,  3478,  3825,  4207,  4627,  5089,
};

/*
 * SCHED_IDLE tasks sort after every other task, by their own deadlines
 * among themselves. Niffies stay below this for some 36 years of uptime.
 */
#define DESKTOP_IDLE_KEY	(0xfULL << 60)

static inline u64 desktop_slice_ns(void)
{
	return (u64)desktop_rr_interval * NSEC_PER_MSEC;
}

static inline u64 desktop_deadline_diff(struct task_struct *p)
{
	return desktop_prio_ratios[PRIO_TO_NICE(p->static_prio) - MIN_NICE] *
	       desktop_slice_ns() / 128;
}

/*
 * Niffies only go forward, and at no less than real time: they follow
 * rq->clock, and when that stalls they still advance by whole jiffies.
 * Both are absolute, so what one gets ahead by is not counted again when
 * the other catches up.
 */
static void update_niffies(struct rq *rq)
{
	struct desktop_rq *dt = &rq->dt;
	long jdiff = jiffies - dt->last_jiffy;
	u64 clock = rq_clock(rq);

	if (jdiff > 0) {
		dt->last_jiffy += jdiff;
		dt->jiffy_niffies += (u64)jdiff * TICK_NSEC;
	}
	if (dt->niffies < dt->jiffy_niffies)
		dt->niffies = dt->jiffy_niffies;
	if (dt->niffies < clock)
		dt->niffies = clock;
}

/* Refill @p's time slice and set its deadline from now, see update_niffies() */
static void desktop_slice_expired(struct rq *rq, struct task_struct *p)
{
	p->dt.time_slice = desktop_slice_ns();
	p->dt.deadline = rq->dt.niffies + desktop_deadline_diff(p);
}

/*
 * A time slice that is nearly used up is as good as used up. SCHED_BATCH
 * tasks, which do not care about latency, get a new slice and a later
 * deadline every time they stop running.
 */
#define DESKTOP_RESCHED_NS	(100 * NSEC_PER_USEC)

static void desktop_check_deadline(struct rq *rq, struct task_struct *p)
{
	if (p->dt.time_slice < DESKTOP_RESCHED_NS || p->policy == SCHED_BATCH)
		desktop_slice_expired(rq, p);
}

static inline u64 desktop_key(struct task_struct *p)
{
	if (task_has_idle_policy(p))
		return p->dt.deadline | DESKTOP_IDLE_KEY;
	return p->dt.deadline;
}

static inline struct task_struct *desktop_task_of(struct skiplist_node *node)
{
	return container_of(node, struct task_struct, dt.node);
}

static inline void update_best_key(struct rq *rq)
{
	struct skiplist_node *first = skiplist_first(&rq->dt.queue);

	WRITE_ONCE(rq->dt.best_key, first ? first->key : U64_MAX);
}

static void __enqueue_desktop(struct rq *rq, struct task_struct *p)
{
	/* The low bits of the clock make a good enough random seed */
	skiplist_insert(&rq->dt.queue, &p->dt.node, desktop_key(p),
			rq_clock(rq) >> 10);
	update_best_key(rq);
}

static void __dequeue_desktop(struct rq *rq, struct task_struct *p)
{
	skiplist_delete(&rq->dt.queue, &p->dt.node);
	update_best_key(rq);
}

static void update_curr_desktop(struct rq *rq)
{
	struct task_struct *curr = rq->donor;
	s64 delta_exec;

	if (curr->sched_class != &desktop_sched_class)
		return;

	delta_exec = update_curr_common(rq);
	if (delta_exec > 0)
		curr->dt.time_slice -= delta_exec;
}

/*
 * The running task is off the queue, as with MuQSS: set_next_task takes
 * it off and put_prev_task puts it back if it is still runnable.
 */
static void enqueue_task_desktop(struct rq *rq, struct task_struct *p, int flags)
{
	__enqueue_desktop(rq, p);
	p->dt.on_rq = true;
	/* Before add_nr_running(): sched_can_stop_tick() reads it */
	rq->nr_gov_queued++;
	add_nr_running(rq, 1);
}

static bool dequeue_task_desktop(struct rq *rq, struct task_struct *p, int flags)
{
	if (task_current_donor(rq, p))
		update_curr_desktop(rq);
	if (skiplist_node_queued(&p->dt.node))
		__dequeue_desktop(rq, p);
	p->dt.on_rq = false;
	rq->nr_gov_queued--;
	sub_nr_running(rq, 1);
	return true;
}

/* An earlier deadline runs first */
static void wakeup_preempt_desktop(struct rq *rq, struct task_struct *p, int flags)
{
	struct task_struct *donor = rq->donor;

	if (donor->sched_class != &desktop_sched_class)
		return;

	update_curr_desktop(rq);
	if (desktop_key(p) < desktop_key(donor) ||
	    donor->dt.time_slice < DESKTOP_RESCHED_NS)
		resched_curr(rq);
}

static struct task_struct *pick_task_desktop(struct rq *rq, struct rq_flags *rf)
{
	struct skiplist_node *first = skiplist_first(&rq->dt.queue);
	struct task_struct *donor = rq->donor;

	/*
	 * This comes before put_prev_task(), so a running task that is still
	 * runnable is not on the queue yet. It runs on if its deadline,
	 * renewed first if its slice is used up, is still the earliest; as
	 * with MuQSS, a task queued with the same deadline goes first.
	 */
	if (donor->sched_class == &desktop_sched_class && donor->dt.on_rq &&
	    !skiplist_node_queued(&donor->dt.node)) {
		update_curr_desktop(rq);
		update_niffies(rq);
		desktop_check_deadline(rq, donor);
		if (!first || desktop_key(donor) < first->key)
			return donor;
	}

	return first ? desktop_task_of(first) : NULL;
}

static void put_prev_task_desktop(struct rq *rq, struct task_struct *p,
				  struct task_struct *next)
{
	update_curr_desktop(rq);
	/* Not if dequeued with DEQUEUE_SAVE, to be enqueued again */
	if (p->dt.on_rq) {
		update_niffies(rq);
		desktop_check_deadline(rq, p);
		__enqueue_desktop(rq, p);
	}
}

static void set_next_task_desktop(struct rq *rq, struct task_struct *p,
				  enum snt_e type)
{
	/* The running task picked again: it was never put back */
	if (type == SNT_REPICK)
		return;

	if (skiplist_node_queued(&p->dt.node))
		__dequeue_desktop(rq, p);
	p->se.exec_start = rq_clock_task(rq);

	/*
	 * The tick is the only thing that ends a slice. A task that starts
	 * in the first half of a tick period is not allowed to run into the
	 * second half of the next one, so the tick takes half a tick off its
	 * slice when it decides whether the slice is used up. Only ticks that
	 * find a desktop task running stamp last_tick: the first slice after
	 * the CPU ran something else, or nothing, gets no dither.
	 */
	if (rq_clock(rq) - rq->dt.last_tick > TICK_NSEC / 2)
		rq->dt.dither = 0;
	else
		rq->dt.dither = TICK_NSEC / 2;
}

/* End the running task's slice when there is not enough of it left */
static void task_tick_desktop(struct rq *rq, struct task_struct *curr, int queued)
{
	update_curr_desktop(rq);
	update_niffies(rq);
	rq->dt.last_tick = rq_clock(rq);

	if (curr->dt.time_slice - (s64)rq->dt.dither < (s64)DESKTOP_RESCHED_NS)
		resched_curr(rq);
}

void __init init_desktop_rq(struct rq *rq)
{
	skiplist_init(&rq->dt.queue);
	rq->dt.best_key = U64_MAX;
	rq->dt.last_jiffy = jiffies;
}

DEFINE_SCHED_CLASS(desktop) = {
	.enqueue_task		= enqueue_task_desktop,
	.dequeue_task		= dequeue_task_desktop,
	.wakeup_preempt		= wakeup_preempt_desktop,
	.pick_task		= pick_task_desktop,
	.put_prev_task		= put_prev_task_desktop,
	.set_next_task		= set_next_task_desktop,
	.task_tick		= task_tick_desktop,
	.update_curr		= update_curr_desktop,
};
