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
 * tasks stay in their own classes. As in MuQSS, a group of CPUs, by default
 * those sharing a cache, can share one queue, and the runqueue lock with
 * it, see desktop_share_mask().
 *
 * Until it is a governor, no task is ever in this class.
 */
#include <linux/debugfs.h>
#include <linux/sched/clock.h>
#include "sched.h"
#include "pelt.h"

/*
 * The time slice every task gets, whatever its nice value, in ms. Tasks of
 * the same nice value take turns at this interval. Set with rr_interval=
 * at boot or through debugfs; a task gets a new value with its next slice.
 *
 * Shorter than MuQSS's 6ms. A task whose slice runs out gets a deadline
 * later than those of most queued tasks, and waits while each of them runs
 * up to the rest of its slice. In a parallel build, compilers that wake
 * from short sleeps keep their earlier deadlines and queue ahead again, so
 * with 6ms the wait outlasts the period of a periodic task such as audio
 * at 5.3ms. The wait shrinks with the slice.
 *
 * Without the hrtick, only the tick ends a slice: below HZ=500 a turn then
 * lasts about a tick, and nice levels get closer to equal shares than
 * the ratios below give. Set rr_interval to a tick or more there.
 */
#define DESKTOP_RR_INTERVAL_MAX		1000
unsigned int sysctl_sched_desktop_rr_interval __read_mostly = 2;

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

/*
 * The slice a task gets: rr_interval, or the slice it asked for with
 * sched_setattr(), within the bounds fair puts on one. The deadline offset
 * scales with it, so a task asking for a shorter slice gets an earlier
 * deadline, for lower latency, but shorter turns.
 */
static inline u64 desktop_task_slice(struct task_struct *p)
{
	if (p->req_slice)
		return clamp_t(u64, p->req_slice, NSEC_PER_MSEC / 10,
			       NSEC_PER_MSEC * 100);
	return (u64)READ_ONCE(sysctl_sched_desktop_rr_interval) * NSEC_PER_MSEC;
}

static inline u64 desktop_deadline_diff(struct task_struct *p)
{
	return desktop_prio_ratios[PRIO_TO_NICE(p->static_prio) - MIN_NICE] *
	       desktop_task_slice(p) / 128;
}

/*
 * Niffies only go forward, and at no less than real time: they follow
 * rq->clock, and when that stalls they still advance by whole jiffies.
 * Both are absolute, so what one gets ahead by is not counted again when
 * the other catches up. A group of CPUs sharing a queue shares them, and
 * they follow the clock of whichever CPU is furthest.
 */
static void update_niffies(struct rq *rq)
{
	struct desktop_rq *dt = desktop_rq_of(rq);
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
	p->dt.time_slice = desktop_task_slice(p);
	p->dt.deadline_diff = desktop_deadline_diff(p);
	p->dt.deadline = desktop_rq_of(rq)->niffies + p->dt.deadline_diff;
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

static inline u64 desktop_key(const struct task_struct *p)
{
	if (idle_policy(p->policy))
		return p->dt.deadline | DESKTOP_IDLE_KEY;
	return p->dt.deadline;
}

static inline struct task_struct *desktop_task_of(struct skiplist_node *node)
{
	return container_of(node, struct task_struct, dt.node);
}

static inline void update_best_key(struct desktop_rq *dq)
{
	struct skiplist_node *first = skiplist_first(&dq->queue);

	WRITE_ONCE(dq->best_key, first ? first->key : U64_MAX);
}

/* Whether @allowed has every online CPU of @group */
static bool desktop_covers(const struct cpumask *group, const struct cpumask *allowed)
{
	const unsigned long *g = cpumask_bits(group), *a = cpumask_bits(allowed);
	const unsigned long *o = cpumask_bits(cpu_online_mask);

	for (int i = 0; i < BITS_TO_LONGS(nr_cpu_ids); i++) {
		if (g[i] & o[i] & ~a[i])
			return false;
	}
	return true;
}

/*
 * Whether @p, queued on @rq while it shares a queue, waits on the CPU's own
 * queue: if it may not leave the CPU, or may not run on every CPU of the
 * group, which would have to pick past it, or if the CPU is not preferred,
 * and so takes no task from the shared queue.
 */
static inline bool desktop_local(struct rq *rq, struct task_struct *p)
{
	int cpu = cpu_of(rq);

	return p->nr_cpus_allowed == 1 || is_migration_disabled(p) ||
	       kthread_is_per_cpu(p) || task_is_blocked(p) ||
	       !cpu_preferred(cpu) ||
	       !desktop_covers(sched_rqshare_group(cpu), p->cpus_ptr);
}

/*
 * Queue @p on @rq. While @rq shares its queue, a task desktop_local() keeps
 * on the CPU goes on its local queue instead, so that the other CPUs of the
 * group need not pick past it: the pick looks at the first of each, and the
 * tick pushes those that may move to an idle CPU. A task gets bound to its
 * CPU only while it runs, and a change of its affinity queues it again, so
 * it is on the right queue until it runs, but when a CPU comes online or
 * stops being preferred, or the task's proxy-execution block ends, while it
 * waits; and for the tasks of a CPU that a group forms again around (see
 * sched_rqshare_cpu_starting()), all on the shared queue.
 */
static void __enqueue_desktop(struct rq *rq, struct task_struct *p)
{
	struct desktop_rq *dq = desktop_rq_of(rq);
	/*
	 * The low bits of the clock make a good enough random seed; it need
	 * not be up to date.
	 */
	unsigned long seed = rq->clock >> 10;

	p->dt.local = rq_share(rq) && desktop_local(rq, p);
	if (p->dt.local) {
		skiplist_insert(&rq->dt.local, &p->dt.node, desktop_key(p), seed);
		return;
	}
	skiplist_insert(&dq->queue, &p->dt.node, desktop_key(p), seed);
	rq->dt.nr_queue++;
	update_best_key(dq);
}

static void __dequeue_desktop(struct rq *rq, struct task_struct *p)
{
	struct desktop_rq *dq = desktop_rq_of(rq);

	if (p->dt.local) {
		skiplist_delete(&rq->dt.local, &p->dt.node);
		return;
	}
	skiplist_delete(&dq->queue, &p->dt.node);
	WARN_ON_ONCE(!rq->dt.nr_queue);
	rq->dt.nr_queue--;
	update_best_key(dq);
}

/*
 * The CPUs running their idle task, kept by the update_idle op while the
 * governor is active and cleared when it becomes active. Read locklessly:
 * it is a hint for placing woken tasks. desktop_queued_for_idle() reads a
 * CPU's bit under that CPU's rq lock, where the CPU's own updates cannot
 * race with it.
 */
static struct cpumask desktop_idle_mask;

void update_idle_desktop(struct rq *rq, bool idle)
{
	int cpu = cpu_of(rq);

	if (!idle) {
		cpumask_clear_cpu(cpu, &desktop_idle_mask);
		return;
	}

	rq->dt.idle_jiffy = jiffies;
	/* A CPU on its way down, or not preferred, takes no more wakeups */
	if (cpu_preferred(cpu))
		cpumask_set_cpu(cpu, &desktop_idle_mask);
}

static void rq_offline_desktop(struct rq *rq)
{
	cpumask_clear_cpu(cpu_of(rq), &desktop_idle_mask);
}

void desktop_activate(void)
{
	struct rq_flags rf;
	u64 niffies = 0;
	int cpu;

	cpumask_clear(&desktop_idle_mask);

	/*
	 * Bring the queues' clocks to the furthest, as desktop_steal() does
	 * for two: a CPU may now use a queue that was unused while it shared
	 * another, and the tasks sched_gov_reshare() queues again keep their
	 * deadlines.
	 */
	for_each_online_cpu(cpu) {
		struct rq *rq = cpu_rq(cpu);

		rq_lock(rq, &rf);
		update_rq_clock(rq);
		update_niffies(rq);
		niffies = max(niffies, desktop_rq_of(rq)->niffies);
		rq_unlock(rq, &rf);
	}
	for_each_online_cpu(cpu) {
		struct rq *rq = cpu_rq(cpu);
		struct desktop_rq *dq;

		rq_lock(rq, &rf);
		dq = desktop_rq_of(rq);
		dq->niffies = max(dq->niffies, niffies);
		rq_unlock(rq, &rf);
	}
}

#ifdef CONFIG_SCHED_RQSHARE
/*
 * Which CPUs share a queue, and the runqueue lock, as MuQSS's rqshare: none,
 * the threads of a core, the cores of a cache (the MC sched domain), those
 * of a NUMA node, or all CPUs. Set with rqshare= at boot or through
 * /sys/kernel/debug/sched/desktop_rqshare. A write takes effect at once
 * while the desktop governor is active (see sched_gov_reshare()), and when
 * it next becomes the active one otherwise.
 */
enum desktop_rqshare {
	DESKTOP_RQSHARE_NONE,
	DESKTOP_RQSHARE_SMT,
	DESKTOP_RQSHARE_MC,
	DESKTOP_RQSHARE_NODE,
	DESKTOP_RQSHARE_ALL,
};

static const char * const desktop_rqshare_names[] = {
	[DESKTOP_RQSHARE_NONE]	= "none",
	[DESKTOP_RQSHARE_SMT]	= "smt",
	[DESKTOP_RQSHARE_MC]	= "mc",
	[DESKTOP_RQSHARE_NODE]	= "node",
	[DESKTOP_RQSHARE_ALL]	= "all",
};

static enum desktop_rqshare desktop_rqshare = DESKTOP_RQSHARE_MC;
/* Serializes writes of desktop_rqshare with their regrouping */
static DEFINE_MUTEX(desktop_rqshare_mutex);

static const struct cpumask *desktop_share_smt(int cpu)
{
#ifdef CONFIG_SCHED_SMT
	return cpu_smt_mask(cpu);
#else
	return cpumask_of(cpu);
#endif
}

static const struct cpumask *desktop_share_mc(int cpu)
{
#ifdef CONFIG_SCHED_MC
	return cpu_coregroup_mask(cpu);
#else
	return desktop_share_smt(cpu);
#endif
}

static const struct cpumask *desktop_share_node(int cpu)
{
	return cpumask_of_node(cpu_to_node(cpu));
}

static const struct cpumask *desktop_share_all(int cpu)
{
	return cpu_possible_mask;
}

sched_rqshare_mask_f desktop_share_mask(void)
{
	switch (READ_ONCE(desktop_rqshare)) {
	case DESKTOP_RQSHARE_SMT:
		return desktop_share_smt;
	case DESKTOP_RQSHARE_MC:
		return desktop_share_mc;
	case DESKTOP_RQSHARE_NODE:
		return desktop_share_node;
	case DESKTOP_RQSHARE_ALL:
		return desktop_share_all;
	default:
		return NULL;
	}
}

static int desktop_rqshare_parse(const char *str)
{
	return sysfs_match_string(desktop_rqshare_names, str);
}

static int __init desktop_rqshare_setup(char *str)
{
	int level = desktop_rqshare_parse(str);

	if (level < 0) {
		pr_warn("sched: rqshare=%s unknown, keeping %s\n", str,
			desktop_rqshare_names[desktop_rqshare]);
		return 1;
	}
	desktop_rqshare = level;
	return 1;
}
__setup("rqshare=", desktop_rqshare_setup);

static int desktop_rqshare_show(struct seq_file *m, void *v)
{
	enum desktop_rqshare cur = READ_ONCE(desktop_rqshare);

	for (int i = 0; i < ARRAY_SIZE(desktop_rqshare_names); i++) {
		if (i)
			seq_putc(m, ' ');
		if (i == cur)
			seq_printf(m, "[%s]", desktop_rqshare_names[i]);
		else
			seq_puts(m, desktop_rqshare_names[i]);
	}
	seq_putc(m, '\n');
	return 0;
}

static ssize_t desktop_rqshare_write(struct file *filp, const char __user *ubuf,
				     size_t cnt, loff_t *ppos)
{
	char buf[16];
	int level;

	if (cnt >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, cnt))
		return -EFAULT;
	buf[cnt] = 0;

	level = desktop_rqshare_parse(buf);
	if (level < 0)
		return level;

	scoped_guard (mutex, &desktop_rqshare_mutex) {
		enum desktop_rqshare old = desktop_rqshare;
		int ret;

		WRITE_ONCE(desktop_rqshare, level);
		ret = sched_gov_reshare(desktop_share_mask);
		if (ret) {
			WRITE_ONCE(desktop_rqshare, old);
			return ret;
		}
	}

	*ppos += cnt;
	return cnt;
}

static int desktop_rqshare_open(struct inode *inode, struct file *filp)
{
	return single_open(filp, desktop_rqshare_show, NULL);
}

static const struct file_operations desktop_rqshare_fops = {
	.open		= desktop_rqshare_open,
	.read		= seq_read,
	.write		= desktop_rqshare_write,
	.llseek		= seq_lseek,
	.release	= single_release,
};

#endif /* CONFIG_SCHED_RQSHARE */

static int __init desktop_rr_interval_setup(char *str)
{
	unsigned int ms;

	if (kstrtouint(str, 0, &ms) || !ms || ms > DESKTOP_RR_INTERVAL_MAX) {
		pr_warn("sched: rr_interval=%s not in 1-%d, keeping %u\n", str,
			DESKTOP_RR_INTERVAL_MAX, sysctl_sched_desktop_rr_interval);
		return 1;
	}
	sysctl_sched_desktop_rr_interval = ms;
	return 1;
}
__setup("rr_interval=", desktop_rr_interval_setup);

static int desktop_rr_interval_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%u\n", READ_ONCE(sysctl_sched_desktop_rr_interval));
	return 0;
}

static ssize_t desktop_rr_interval_write(struct file *filp, const char __user *ubuf,
					 size_t cnt, loff_t *ppos)
{
	unsigned int ms;
	int ret;

	ret = kstrtouint_from_user(ubuf, cnt, 0, &ms);
	if (ret)
		return ret;
	if (!ms || ms > DESKTOP_RR_INTERVAL_MAX)
		return -EINVAL;
	WRITE_ONCE(sysctl_sched_desktop_rr_interval, ms);

	*ppos += cnt;
	return cnt;
}

static int desktop_rr_interval_open(struct inode *inode, struct file *filp)
{
	return single_open(filp, desktop_rr_interval_show, NULL);
}

static const struct file_operations desktop_rr_interval_fops = {
	.open		= desktop_rr_interval_open,
	.read		= seq_read,
	.write		= desktop_rr_interval_write,
	.llseek		= seq_lseek,
	.release	= single_release,
};

void __init desktop_debugfs_init(struct dentry *parent)
{
	debugfs_create_file("desktop_rr_interval", 0644, parent, NULL,
			    &desktop_rr_interval_fops);
#ifdef CONFIG_SCHED_RQSHARE
	debugfs_create_file("desktop_rqshare", 0644, parent, NULL,
			    &desktop_rqshare_fops);
#endif
}

/* How far apart two CPUs are, the closest first */
enum desktop_locality {
	DESKTOP_SAME_CPU,
	DESKTOP_SAME_CORE,	/* SMT siblings */
	DESKTOP_SAME_CACHE,	/* sharing the last level cache */
	DESKTOP_SAME_NODE,
	DESKTOP_OTHER_NODE,
};

static enum desktop_locality desktop_locality(int a, int b)
{
	if (a == b)
		return DESKTOP_SAME_CPU;
	if (cpumask_test_cpu(b, topology_sibling_cpumask(a)))
		return DESKTOP_SAME_CORE;
	if (cpus_share_cache(a, b))
		return DESKTOP_SAME_CACHE;
	if (cpu_to_node(a) == cpu_to_node(b))
		return DESKTOP_SAME_NODE;
	return DESKTOP_OTHER_NODE;
}

/*
 * The ranking of idle CPUs for a woken task, from MuQSS: the lower the
 * better. Its own CPU comes first. Then, in order: another thread of its
 * core; another core sharing its cache, with the cache idle, then busy;
 * another cache on its node, likewise; then the same with busy SMT
 * siblings; then other nodes. Of two otherwise equal cores, one with an
 * idle sibling beats one with no sibling, which on hybrid CPUs prefers the
 * cores with SMT. Of two equal CPUs, the one that went idle last is
 * likelier to still run at a high frequency.
 *
 * A CPU's bit in desktop_idle_mask stays set until the CPU switches away
 * from idle, so it is still set for a CPU a task was just woken onto,
 * queued there or on its wake list. Such a CPU, or a preempted vCPU,
 * ranks after every CPU that available_idle_cpu() finds idle: a second
 * wakeup in that window (pthread_cond_broadcast()) would otherwise land
 * on the same CPU and wait behind the first while other CPUs idle. It
 * still beats preempting a running task, when no CPU is truly idle. For
 * the same reason such a CPU makes its SMT siblings rank as having a busy
 * sibling: a task woken onto it will soon run there, and a second task
 * woken onto its sibling would share a core while other cores idle.
 */
#define DESKTOP_IDLE_NO_SIBLING		BIT(0)
#define DESKTOP_IDLE_DIFF_THREAD	BIT(1)
#define DESKTOP_IDLE_DIFF_CORE		BIT(2)
#define DESKTOP_IDLE_CACHE_BUSY		BIT(3)
#define DESKTOP_IDLE_DIFF_CACHE		BIT(4)
#define DESKTOP_IDLE_THREAD_BUSY	BIT(5)
#define DESKTOP_IDLE_DIFF_NODE		BIT(6)
#define DESKTOP_IDLE_NOT_AVAILABLE	BIT(7)

/*
 * Whether an SMT sibling of @cpu runs, or is about to run, a task. The
 * candidates, @idle, were each tested once by desktop_best_idle_cpu(),
 * those idle going into @avail; a sibling that is not a candidate (not
 * allowed or not preferred) is tested here.
 */
static bool desktop_sibling_busy(int cpu, const struct cpumask *siblings,
				 const struct cpumask *idle,
				 const struct cpumask *avail)
{
	int sib;

	for_each_cpu_andnot(sib, siblings, avail) {
		if (sib == cpu)
			continue;
		if (cpumask_test_cpu(sib, idle) ||
		    !cpumask_test_cpu(sib, &desktop_idle_mask) ||
		    !available_idle_cpu(sib))
			return true;
	}
	return false;
}

static unsigned int desktop_idle_rank(int prev_cpu, int cpu,
				      const struct cpumask *idle,
				      const struct cpumask *avail)
{
	const struct cpumask *siblings = topology_sibling_cpumask(cpu);
	struct sched_domain *llc;
	unsigned int rank = 0;

	switch (desktop_locality(prev_cpu, cpu)) {
	case DESKTOP_SAME_CPU:
		return 0;
	case DESKTOP_SAME_CORE:
		rank |= DESKTOP_IDLE_DIFF_THREAD;
		break;
	case DESKTOP_SAME_CACHE:
		rank |= DESKTOP_IDLE_DIFF_CORE;
		break;
	case DESKTOP_SAME_NODE:
		rank |= DESKTOP_IDLE_DIFF_CACHE;
		break;
	case DESKTOP_OTHER_NODE:
		rank |= DESKTOP_IDLE_DIFF_NODE;
		break;
	}

	llc = rcu_dereference_all(per_cpu(sd_llc, cpu));
	if (llc && !cpumask_subset(sched_domain_span(llc), &desktop_idle_mask))
		rank |= DESKTOP_IDLE_CACHE_BUSY;

	if (cpumask_weight(siblings) == 1)
		rank |= DESKTOP_IDLE_NO_SIBLING;
	else if (desktop_sibling_busy(cpu, siblings, idle, avail))
		rank |= DESKTOP_IDLE_THREAD_BUSY;

	return rank;
}

static DEFINE_PER_CPU(cpumask_var_t, desktop_avail_mask);

/*
 * The best CPU of @idle for a task whose previous CPU is @prev_cpu. The
 * caller has interrupts disabled, for the per-CPU masks.
 */
static int desktop_best_idle_cpu(int prev_cpu, const struct cpumask *idle)
{
	struct cpumask *avail = this_cpu_cpumask_var_ptr(desktop_avail_mask);
	unsigned int best_rank = UINT_MAX;
	unsigned long best_idle_jiffy = 0;
	int cpu, best_cpu = -1;

	lockdep_assert_irqs_disabled();

	if (cpumask_test_cpu(prev_cpu, idle) && available_idle_cpu(prev_cpu))
		return prev_cpu;

	/* Each CPU once, as the ranking of its siblings reads it too */
	cpumask_clear(avail);
	for_each_cpu(cpu, idle) {
		if (available_idle_cpu(cpu))
			__cpumask_set_cpu(cpu, avail);
	}

	for_each_cpu(cpu, idle) {
		unsigned int rank = desktop_idle_rank(prev_cpu, cpu, idle, avail);
		unsigned long idle_jiffy = READ_ONCE(cpu_rq(cpu)->dt.idle_jiffy);

		if (!cpumask_test_cpu(cpu, avail))
			rank |= DESKTOP_IDLE_NOT_AVAILABLE;

		if (rank < best_rank ||
		    (rank == best_rank && time_after(idle_jiffy, best_idle_jiffy))) {
			best_cpu = cpu;
			best_rank = rank;
			best_idle_jiffy = idle_jiffy;
		}
	}
	return best_cpu;
}

static DEFINE_PER_CPU(cpumask_var_t, desktop_select_mask);

/*
 * Where to wake @p, from MuQSS's select_best_cpu() and try_preempt(): an
 * idle CPU if there is one, the best by desktop_idle_rank(). Otherwise the
 * closest CPU whose running desktop task has a later deadline than @p, for
 * @p to preempt it; SCHED_IDLE tasks preempt nothing. Otherwise the least
 * loaded CPU, the closest of equals. Only preferred CPUs are looked at
 * (see Documentation/scheduler/sched-paravirt.rst), unless @p may run on
 * none of them.
 */
static int select_task_rq_desktop(struct task_struct *p, int prev_cpu, int wake_flags)
{
	struct cpumask *mask = this_cpu_cpumask_var_ptr(desktop_select_mask);
	enum desktop_locality best_loc = DESKTOP_OTHER_NODE + 1;
	unsigned int best_load = UINT_MAX;
	u64 key = desktop_key(p), best_key = 0;
	int cpu, preempt_cpu = -1, load_cpu = -1;
	bool can_preempt = !task_has_idle_policy(p);
	const struct cpumask *cpus = cpu_preferred_mask;

	if (IS_ENABLED(CONFIG_PREFERRED_CPU) &&
	    !cpumask_intersects(p->cpus_ptr, cpus))
		cpus = cpu_active_mask;

	guard(rcu)();

	if (cpumask_and(mask, p->cpus_ptr, &desktop_idle_mask) &&
	    cpumask_and(mask, mask, cpus)) {
		cpu = desktop_best_idle_cpu(prev_cpu, mask);
		if (cpu >= 0)
			return cpu;
	}

	/* Not worth moving a running task to preempt another, on exec */
	if (wake_flags & WF_EXEC)
		return prev_cpu;

	for_each_cpu_and(cpu, p->cpus_ptr, cpus) {
		struct rq *rq = cpu_rq(cpu);
		enum desktop_locality loc = desktop_locality(prev_cpu, cpu);
		u64 curr_key = READ_ONCE(rq->dt.curr_key);
		unsigned int load = READ_ONCE(rq->nr_running);

		if (can_preempt && curr_key > key &&
		    (loc < best_loc || (loc == best_loc && curr_key > best_key))) {
			preempt_cpu = cpu;
			best_loc = loc;
			best_key = curr_key;
		}
		if (preempt_cpu < 0 &&
		    (load < best_load ||
		     (load == best_load &&
		      loc < desktop_locality(prev_cpu, load_cpu)))) {
			load_cpu = cpu;
			best_load = load;
		}
	}

	if (preempt_cpu >= 0)
		return preempt_cpu;
	if (load_cpu >= 0)
		return load_cpu;
	return prev_cpu;
}

/*
 * An estimate of the PELT clock of @rq, whose lock is not held: its
 * desktop average's last update, which is current while it runs desktop
 * tasks. An idle CPU's is as of when it went idle: add the time since, as
 * migrate_se_pelt_lag() does for fair. A CPU busy with tasks of another
 * class updates its clock from the tick, which a 64-bit CPU can read.
 */
static u64 desktop_pelt_clock_estimate(struct rq *rq)
{
	u64 now = u64_u32_load_copy(rq->avg_gov.last_update_time,
				    rq->avg_gov_last_update_time_copy);
	bool idle;

	rcu_read_lock();
	idle = is_idle_task(rcu_dereference_all(rq->curr));
	rcu_read_unlock();

	if (idle) {
#ifdef CONFIG_NO_HZ_COMMON
		u64 idle_pelt = u64_u32_load(rq->clock_pelt_idle);

		/* Paired with _update_idle_rq_clock_pelt(), as in fair */
		smp_rmb();
		if (idle_pelt > now)
			now = idle_pelt + sched_clock_cpu(cpu_of(rq)) -
			      u64_u32_load(rq->clock_idle);
#endif
	} else if (IS_ENABLED(CONFIG_64BIT)) {
		/*
		 * Read unordered: in the few instructions where the CPU goes
		 * idle, the new clock_pelt may be seen with the old
		 * lost_idle_time, which may decay a sleeping task more.
		 */
		u64 clock = READ_ONCE(rq->clock_pelt) - READ_ONCE(rq->lost_idle_time);

		if ((s64)(clock - now) > 0)
			now = clock;
	}
	return now;
}

/*
 * @p moves to @new_cpu: its utilization is to be counted there from now
 * on, with no decay for the time since, which the clock of @new_cpu does
 * not measure. A queued task was brought up to date as it was taken off
 * its old CPU, see dequeue_task_desktop(). One that sleeps, waking or
 * having its affinity changed, is decayed up to an estimate of its old
 * CPU's clock, as fair does.
 */
static void migrate_task_rq_desktop(struct task_struct *p, int new_cpu)
{
	struct sched_avg *sa = &p->se.avg;

	if (sa->last_update_time)
		update_gov_task_load_avg(desktop_pelt_clock_estimate(task_rq(p)),
					 &p->se, 0, 0);
	sa->last_update_time = 0;
}

static void update_curr_desktop(struct rq *rq)
{
	struct task_struct *curr = rq->donor;
	s64 delta_exec;

	if (curr->sched_class != &desktop_sched_class)
		return;

	delta_exec = update_curr_common(rq);
	if (delta_exec <= 0)
		return;

	curr->dt.time_slice -= delta_exec;
	/*
	 * Charge the fair server whether or not it picked @curr: the time
	 * desktop tasks get anyway counts against what it must give them.
	 */
	dl_server_update(&rq->fair_server, delta_exec);
}

/*
 * As MuQSS's resched_suitable_idle(): @p, queued, or put back, on the queue
 * @rq shares while @rq runs something else, may run at once on an idle CPU
 * of the group, whose pick then takes it, as __schedule() has it pick even
 * with nothing queued for it. The lock of that CPU's rq is @rq's.
 */
static void desktop_kick_idle(struct rq *rq, struct task_struct *p)
{
	struct rq *share = rq_share(rq);
	int cpu;

	for_each_cpu_and(cpu, &desktop_idle_mask, sched_rqshare_group(cpu_of(rq))) {
		struct rq *idle = cpu_rq(cpu);

		if (idle != rq && rq_share(idle) == share &&
		    cpumask_test_cpu(cpu, p->cpus_ptr)) {
			resched_curr(idle);
			return;
		}
	}
}

/*
 * End @p's slice with the hrtick, when it can: on time, rather than at the
 * first tick after (see set_next_task_desktop()). The hrtick calls
 * task_tick_desktop() with @queued set, which ends a slice that is used
 * up, or arms the hrtick again for what is left of it.
 *
 * Only while a task waits on a queue this CPU picks from: with none, the
 * end of the slice only gives @p a new one and a later deadline, which the
 * tick does as well, and a task queued later arms it, see
 * desktop_hrtick_update(). A task waiting on another CPU's queue is that
 * CPU's to run at the end of its own slice. Arming it for nothing costs a
 * timer interrupt per slice, which in a guest is an exit to the host or
 * two: with short slices, enough to slow a task running alone by a third.
 */
static bool desktop_hrtick_start(struct rq *rq, struct task_struct *p)
{
#ifdef CONFIG_SCHED_HRTICK
	/*
	 * A nohz_full CPU sharing a queue may have its tick stopped while
	 * tasks wait on the group's queue: sched_can_stop_tick() counts the
	 * tasks queued for this CPU only. There, arm the hrtick always.
	 */
	if (hrtick_enabled_desktop(rq) &&
	    (skiplist_first(&desktop_rq_of(rq)->queue) ||
	     skiplist_first(&rq->dt.local) ||
	     (rq_share(rq) && tick_nohz_full_cpu(cpu_of(rq))))) {
		hrtick_start(rq, max_t(s64, p->dt.time_slice, 0));
		return true;
	}
#endif
	return false;
}

/*
 * @p was queued on @rq: arm the hrtick for the rest of the running task's
 * slice, if it is not armed already. As fair's hrtick_update(). In a group
 * sharing a queue, only for @rq: the other CPUs of the group see @p at
 * their next tick, or when they next switch tasks; on a nohz_full CPU,
 * whose tick may be stopped, the hrtick is armed anyway.
 */
static void desktop_hrtick_update(struct rq *rq, struct task_struct *p)
{
#ifdef CONFIG_SCHED_HRTICK
	struct task_struct *donor = rq->donor;

	/*
	 * hrtick_schedule_exit() cancels the hrtick only on a switch to
	 * idle, so an active one may be left from an earlier slice, armed
	 * for at most a slice from then, and is left as it is: when it
	 * fires, task_tick_desktop() ends this slice if it is used up, or
	 * arms the hrtick again for what is left of it.
	 */
	if (donor == p || donor->sched_class != &desktop_sched_class ||
	    !hrtick_enabled_desktop(rq) || hrtick_active(rq))
		return;

	update_curr_desktop(rq);
	/* The hrtick ends the slice now, on time: no dither, as at its start */
	if (desktop_hrtick_start(rq, donor))
		rq->dt.dither = 0;
#endif
}

/*
 * Schedstats, kept as rt keeps them: a task waits from when it is queued,
 * or put back after it ran, until it runs or is dequeued; its sleep or
 * block is timed from a sleeping dequeue to its wakeup. The generic
 * helpers also emit the sched_stat_{wait,sleep,iowait,blocked} events. A
 * task moved to another CPU is migrating while it is dequeued and queued
 * again, and the helpers carry its wait across. As with rt, a change to
 * the running task (a save and restore around it) and the proxy putting
 * back its donor each count a wait of about zero.
 */
static inline void desktop_stats_wait_start(struct rq *rq, struct task_struct *p)
{
	if (schedstat_enabled())
		__update_stats_wait_start(rq, p, &p->stats);
}

static inline void desktop_stats_wait_end(struct rq *rq, struct task_struct *p)
{
	if (schedstat_enabled())
		__update_stats_wait_end(rq, p, &p->stats);
}

static inline void desktop_stats_enqueue(struct rq *rq, struct task_struct *p,
					 int flags)
{
	if (!schedstat_enabled())
		return;
	if (flags & ENQUEUE_WAKEUP)
		__update_stats_enqueue_sleeper(rq, p, &p->stats);
	__update_stats_wait_start(rq, p, &p->stats);
}

static inline void desktop_stats_dequeue(struct rq *rq, struct task_struct *p,
					 int flags)
{
	unsigned int state;

	if (!schedstat_enabled())
		return;
	/* Waiting: on a queue, not running and not the proxy's donor */
	if (skiplist_node_queued(&p->dt.node))
		__update_stats_wait_end(rq, p, &p->stats);
	if (!(flags & DEQUEUE_SLEEP))
		return;
	state = READ_ONCE(p->__state);
	if (state & TASK_INTERRUPTIBLE)
		__schedstat_set(p->stats.sleep_start, rq_clock(rq));
	if (state & TASK_UNINTERRUPTIBLE)
		__schedstat_set(p->stats.block_start, rq_clock(rq));
}

/* Bring this CPU's running time and runnable tasks up to now */
static void desktop_update_rq_avg(struct rq *rq, bool running)
{
	update_gov_rq_load_avg(rq_clock_pelt(rq), rq, running);
}

/*
 * Bring @p's utilization up to now, as fair keeps a task's: it grows while
 * @p runs and decays while it waits or sleeps. While @p is in the class,
 * it is part of the sum of its CPU's, which schedutil chooses the
 * frequency from, so that the frequency follows the task when it moves,
 * rather than having to ramp up again on the CPU it moved to.
 */
static void desktop_update_util(struct rq *rq, struct task_struct *p,
				int running)
{
	struct sched_avg *sa = &p->se.avg;
	u64 now = rq_clock_pelt(rq);

	/* Moved here, already up to date, see migrate_task_rq_desktop() */
	if (!sa->last_update_time)
		sa->last_update_time = now;
	update_gov_task_load_avg(now, &p->se, p->dt.on_rq, running);
	if (p->dt.on_rq) {
		WRITE_ONCE(rq->dt.util_avg,
			   rq->dt.util_avg + sa->util_avg - p->dt.util);
		p->dt.util = sa->util_avg;
	}
}

/*
 * The running task is off the queue, as with MuQSS: set_next_task takes
 * it off and put_prev_task puts it back if it is still runnable.
 */
static void enqueue_task_desktop(struct rq *rq, struct task_struct *p, int flags)
{
	check_schedstat_required();
	desktop_stats_enqueue(rq, p, flags);
	__enqueue_desktop(rq, p);
	desktop_update_util(rq, p, 0);
	p->dt.on_rq = true;
	p->dt.util = p->se.avg.util_avg;
	WRITE_ONCE(rq->dt.util_avg, rq->dt.util_avg + p->dt.util);
	if (sched_feat(UTIL_EST)) {
		p->dt.util_est = READ_ONCE(p->se.avg.util_est) & ~UTIL_AVG_UNCHANGED;
		WRITE_ONCE(rq->dt.util_est, rq->dt.util_est + p->dt.util_est);
	}
	/* Not for a task moved here to run, see desktop_move() */
	if (rq_share(rq) && !p->dt.local && !rq->dt.moving &&
	    !is_idle_task(rq->curr))
		desktop_kick_idle(rq, p);
	if (!rq->dt.moving)
		desktop_hrtick_update(rq, p);
	/* The first desktop task on this CPU needs the fair server */
	if (!rq->nr_gov_queued)
		dl_server_start(&rq->fair_server);
	/*
	 * Up to now, with one task fewer runnable. Only another task can
	 * have been running desktop: @p itself is enqueued while running
	 * only when it changes class or attributes, and the time since the
	 * last update may then have been spent in another class.
	 */
	desktop_update_rq_avg(rq, rq->donor != p &&
			      rq->donor->sched_class == &desktop_sched_class);
	/* Before add_nr_running(): sched_can_stop_tick() reads it */
	rq->nr_gov_queued++;
	add_nr_running(rq, 1);

	cpufreq_update_util(rq, p->in_iowait ? SCHED_CPUFREQ_IOWAIT : 0);
}

static bool dequeue_task_desktop(struct rq *rq, struct task_struct *p, int flags)
{
	if (task_current_donor(rq, p))
		update_curr_desktop(rq);
	desktop_stats_dequeue(rq, p, flags);
	if (skiplist_node_queued(&p->dt.node))
		__dequeue_desktop(rq, p);
	desktop_update_util(rq, p, task_current_donor(rq, p));
	WRITE_ONCE(rq->dt.util_avg, rq->dt.util_avg - p->dt.util);
	WRITE_ONCE(rq->dt.util_est, rq->dt.util_est - p->dt.util_est);
	p->dt.util = 0;
	p->dt.util_est = 0;
	p->dt.on_rq = false;
	/* The end of an activation: a sample of what @p needs */
	if (flags & DEQUEUE_SLEEP)
		util_est_update(&p->se);
	/*
	 * Up to date, and to be counted on another CPU, whose clock it is
	 * not: whether set_task_cpu() or __set_task_cpu() moves it, the
	 * next enqueue starts it from there.
	 */
	if (task_on_rq_migrating(p))
		p->se.avg.last_update_time = 0;
	/* Up to now, with one task more runnable */
	desktop_update_rq_avg(rq, rq->donor->sched_class == &desktop_sched_class);
	rq->nr_gov_queued--;
	sub_nr_running(rq, 1);
	return true;
}

/* An earlier deadline runs first */
static void wakeup_preempt_desktop(struct rq *rq, struct task_struct *p, int flags)
{
	struct task_struct *donor = rq->donor;

	/* A task of a higher class: wakeup_preempt() rescheduled already */
	if (p->sched_class != &desktop_sched_class ||
	    donor->sched_class != &desktop_sched_class)
		return;

	update_curr_desktop(rq);
	if (desktop_key(p) < desktop_key(donor) ||
	    donor->dt.time_slice < DESKTOP_RESCHED_NS)
		resched_curr(rq);
}

/* Whether @p, queued on @src, may be moved to @cpu and run there now */
static bool desktop_can_take(struct rq *src, struct task_struct *p, int cpu)
{
	/* Put back on the queue, but not yet switched out */
	if (task_on_cpu(src, p))
		return false;
	if (is_migration_disabled(p) || kthread_is_per_cpu(p))
		return false;
	/* Proxy execution would only send it back to its lock's owner */
	if (task_is_blocked(p))
		return false;
	return cpumask_test_cpu(cpu, p->cpus_ptr);
}

/*
 * Whether @p, queued for another CPU, waits for that CPU to leave idle: a
 * task queued for that CPU while it idled, whose pick it then is, one woken
 * there (select_task_rq_desktop()) or pushed there (desktop_push_idle()).
 * A CPU with a task of its own to run, its current task still runnable,
 * one on its local queue or one queued for it, does not take such a task:
 * taking it leaves the CPU's own task to wait in its place instead,
 * beside the idle CPU, which then finds nothing to do. With short slices
 * the tasks take turns at that, one waiting after every end of a slice;
 * and CPUs woken together for tasks woken together take each other's, one
 * after the other, until the last finds nothing and one task waits behind
 * another. A CPU with nothing of its own takes it, in case the CPU it
 * waits for is slow to leave idle. A task queued for a preempted vCPU
 * waits for the host to run that vCPU again, not for it to leave idle,
 * so any CPU takes it. Any other task is taken: one put back by a
 * preempted CPU is queued for a busy CPU; an idle CPU of its group may be
 * kicked for it (desktop_kick_idle()) and takes whichever task is left,
 * and one outside the group is not woken for it. The caller holds the
 * lock of @p's rq, which in a group sharing a queue is every member's;
 * update_idle_desktop() for task_cpu(@p) runs under it, so neither
 * task_cpu(@p) nor its bit changes here, but for desktop_activate()
 * clearing the whole mask, after which @p is taken.
 */
static bool desktop_queued_for_idle(struct task_struct *p)
{
	int cpu = task_cpu(p);

	return cpumask_test_cpu(cpu, &desktop_idle_mask) && cpu_preferred(cpu) &&
	       !vcpu_is_preempted(cpu);
}

/*
 * Move @p, queued on @src, to @rq, where it is to run. The caller holds the
 * lock of both, and has checked desktop_can_take().
 */
static void desktop_move(struct rq *rq, struct rq *src, struct task_struct *p)
{
	struct rq_flags srf;

	rq_pin_lock(src, &srf);
	update_rq_clock(src);
	deactivate_task(src, p, DEQUEUE_NOCLOCK);
	set_task_cpu(p, cpu_of(rq));
	rq_unpin_lock(src, &srf);

	rq->dt.moving = true;
	activate_task(rq, p, ENQUEUE_NOCLOCK);
	rq->dt.moving = false;
}

/*
 * MuQSS's earliest_deadline_task(): rather than balancing load, take the
 * task with the earliest deadline from any other queue, if it is earlier
 * than @best_key. A queue is only looked at if its best key, read
 * locklessly, is earlier, and only if its lock can be taken without
 * waiting: @rq stays locked throughout, so nothing seen here changes. The
 * queue is searched past its first task for one that may run here. At
 * most one other queue stays locked, the one with the best task so far.
 * The queue @rq shares with its group, if it does, pick_task_desktop()
 * looked at already. @own: @rq has a task of its own to run, so tasks for
 * which desktop_queued_for_idle() is true are skipped.
 */
static struct task_struct *desktop_steal(struct rq *rq, u64 best_key,
					 bool own)
{
	struct desktop_rq *dq = desktop_rq_of(rq), *chosen_dq;
	struct task_struct *best = NULL;
	struct rq *chosen = NULL;
	int this_cpu = cpu_of(rq);
	int cpu;

	/* A CPU going down, or not preferred, takes no more tasks, as in fair */
	if (!cpu_preferred(this_cpu))
		return NULL;

	for_each_cpu_wrap(cpu, cpu_online_mask, this_cpu + 1) {
		struct rq *src = cpu_rq(cpu);
		struct desktop_rq *sq = desktop_rq_of(src);
		struct task_struct *found = NULL;
		struct skiplist_node *node;

		/* A group is looked at once, from its first online CPU */
		if (rq_share(src) &&
		    cpu != cpumask_first_and(sched_rqshare_group(cpu), cpu_online_mask))
			continue;
		if (sq == dq || READ_ONCE(sq->best_key) >= best_key)
			continue;
		if (!raw_spin_rq_trylock(src))
			continue;

		for (node = skiplist_first(&sq->queue);
		     node && node != &sq->queue.head && node->key < best_key;
		     node = node->next[0]) {
			struct task_struct *t = desktop_task_of(node);

			if (own && desktop_queued_for_idle(t))
				continue;
			if (desktop_can_take(task_rq(t), t, this_cpu)) {
				found = t;
				break;
			}
		}

		if (!found) {
			raw_spin_rq_unlock(src);
			continue;
		}
		if (chosen)
			raw_spin_rq_unlock(chosen);
		chosen = src;
		best = found;
		best_key = node->key;
	}

	if (!best)
		return NULL;

	/*
	 * Deadlines are in niffies, and the truth can only be the later: this
	 * CPU's are up to date, so the other queue's need not be updated.
	 */
	update_niffies(rq);
	chosen_dq = desktop_rq_of(chosen);
	if (chosen_dq->niffies > dq->niffies)
		dq->niffies = chosen_dq->niffies;
	else
		chosen_dq->niffies = dq->niffies;
	desktop_move(rq, task_rq(best), best);
	raw_spin_rq_unlock(chosen);

	return best;
}

struct task_struct *pick_task_desktop(struct rq *rq, struct rq_flags *rf)
{
	struct desktop_rq *dq = desktop_rq_of(rq);
	struct task_struct *donor = rq->donor, *p = NULL, *t = NULL, *stolen;
	bool preferred, own, runs_on = false;
	struct skiplist_node *node;
	int cpu = cpu_of(rq);
	u64 key = U64_MAX;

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
		p = donor;
		key = desktop_key(donor);
		runs_on = true;
	}

	/* The tasks that may run only here, while the queue is shared */
	node = skiplist_first(&rq->dt.local);
	if (node && node->key <= key) {
		p = desktop_task_of(node);
		key = node->key;
	}

	/*
	 * The first queued task that may run here. In a queue shared by a
	 * group of CPUs, that is the first one but for tasks not allowed
	 * here, or put back by another CPU of the group but not yet switched
	 * out; a task queued for another CPU is moved here, once no other
	 * group's queue has an earlier one. A CPU going down, or not
	 * preferred, takes only its own: while it shares a queue, those
	 * queued from then on are on its local queue, see desktop_local(),
	 * but those queued before wait on the queue, and a CPU going down
	 * must run them for balance_push() to move them away; it looks only
	 * while it has any. Else they are all its own. Core scheduling
	 * picks for the siblings of a core together, and needs a pick to
	 * change nothing; but there the queue is not shared, see
	 * sched_rqshare_lock(), and its tasks are all this CPU's.
	 */
	preferred = cpu_preferred(cpu);
	/* Its current task, or one on its local queue or queued for it */
	own = runs_on || p || rq->dt.nr_queue;
	for (node = preferred || rq->dt.nr_queue ? skiplist_first(&dq->queue) : NULL;
	     node && node != &dq->queue.head && node->key <= key;
	     node = node->next[0]) {
		struct task_struct *n = desktop_task_of(node);
		struct rq *src = task_rq(n);

		if (src == rq ||
		    (preferred && !(own && desktop_queued_for_idle(n)) &&
		     desktop_can_take(src, n, cpu))) {
			t = n;
			key = node->key;
			break;
		}
	}

	stolen = sched_core_enabled(rq) ? NULL : desktop_steal(rq, key, own);
	if (stolen) {
		p = stolen;
	} else if (t) {
		if (task_rq(t) != rq)
			desktop_move(rq, task_rq(t), t);
		p = t;
	}

	/* Not set_next_task() again: keep its key current */
	if (p && p == donor)
		WRITE_ONCE(rq->dt.curr_key, key);

	return p;
}

static void put_prev_task_desktop(struct rq *rq, struct task_struct *p,
				  struct task_struct *next)
{
	update_curr_desktop(rq);
	update_gov_rq_load_avg(rq_clock_pelt(rq), rq, 1);
	desktop_update_util(rq, p, 1);
	WRITE_ONCE(rq->dt.curr_key, 0);
	/* Not if dequeued with DEQUEUE_SAVE, to be enqueued again */
	if (p->dt.on_rq) {
		update_niffies(rq);
		desktop_check_deadline(rq, p);
		desktop_stats_wait_start(rq, p);
		__enqueue_desktop(rq, p);
		if (rq_share(rq) && !p->dt.local)
			desktop_kick_idle(rq, p);
	}
}

static void set_next_task_desktop(struct rq *rq, struct task_struct *p,
				  enum snt_e type)
{
	/*
	 * The running task picked again: it was never put back, but
	 * pick_task_desktop() may have given it a new slice.
	 */
	if (type == SNT_REPICK) {
		desktop_hrtick_start(rq, p);
		return;
	}

	if (skiplist_node_queued(&p->dt.node)) {
		desktop_stats_wait_end(rq, p);
		__dequeue_desktop(rq, p);
	}
	p->se.exec_start = rq_clock_task(rq);
	WRITE_ONCE(rq->dt.curr_key, desktop_key(p));
	/* Up to now this CPU ran something else, and @p waited */
	update_gov_rq_load_avg(rq_clock_pelt(rq), rq, 0);
	desktop_update_util(rq, p, 0);

	/*
	 * Without the hrtick, the tick is the only thing that ends a slice. A
	 * task that starts in the first half of a tick period is not allowed
	 * to run into the second half of the next one, so the tick takes half
	 * a tick off its slice when it decides whether the slice is used up.
	 * Only ticks that find a desktop task running stamp last_tick, not
	 * the hrtick: the first slice after the CPU ran something else, or
	 * nothing, gets no dither.
	 */
	if (desktop_hrtick_start(rq, p) ||
	    rq_clock(rq) - rq->dt.last_tick > TICK_NSEC / 2)
		rq->dt.dither = 0;
	else
		rq->dt.dither = TICK_NSEC / 2;
}

/* End the running task's slice when there is not enough of it left */
static void task_tick_desktop(struct rq *rq, struct task_struct *curr, int queued)
{
	update_curr_desktop(rq);
	update_niffies(rq);

	if (queued) {
		/*
		 * The hrtick, armed for the end of the slice in wall time. The
		 * slice is charged in task time, which falls behind wall time by
		 * the irq and steal time taken meanwhile, when those are
		 * accounted: end the slice if it is used up, else arm the
		 * hrtick again for what is left.
		 */
		if (curr->dt.time_slice < (s64)DESKTOP_RESCHED_NS)
			resched_curr(rq);
		else
			desktop_hrtick_start(rq, curr);
		return;
	}

	rq->dt.last_tick = rq_clock(rq);
	update_gov_rq_load_avg(rq_clock_pelt(rq), rq, 1);
	desktop_update_util(rq, curr, 1);
	cpufreq_update_util(rq, 0);

	/*
	 * With the dither, the slice is over while up to half a tick of it
	 * is left: use it up, so that pick_task_desktop() renews it, rather
	 * than picking the task again with what is left, to run to the next
	 * tick.
	 */
	if (curr->dt.time_slice - (s64)rq->dt.dither < (s64)DESKTOP_RESCHED_NS) {
		curr->dt.time_slice = 0;
		resched_curr(rq);
	}

	/* As fair: NUMA balancing scans from the tick, not the hrtick */
	if (static_branch_unlikely(&sched_numa_balancing))
		task_tick_numa(rq, curr);
}

/*
 * As MuQSS's default yield: give way only to an earlier deadline. The
 * schedule() that follows does that, as pick_task_desktop() keeps the
 * yielding task running if its deadline is still the earliest.
 */
static void yield_task_desktop(struct rq *rq)
{
}

/*
 * The yield_skip op: whether that pick is sure to keep @p, the current
 * task, running, so that sched_yield() need not take the runqueue lock,
 * which all the CPUs sharing a queue contend for. Called with preemption
 * disabled and no lock held, so the keys are read locklessly; a task
 * queued just after the reads could as well have come just after the
 * pick. Whatever the pick might do differently takes the lock:
 *
 *  - renew @p's slice and deadline first: a slice used up, counting what
 *    @p ran since its last update, a SCHED_BATCH task, or a reschedule
 *    already due;
 *  - take a task from the shared queue with a deadline as early as @p's,
 *    or from the CPU's local queue, which has no best key to read, so
 *    any task there counts;
 *  - take an earlier task from another group's queue, see desktop_steal();
 *  - push @p off a CPU going offline (balance_push()).
 */
bool desktop_yield_skip(struct task_struct *p)
{
	struct rq *rq = this_rq();
	struct desktop_rq *dq = desktop_rq_of(rq);
	u64 key = desktop_key(p);
	s64 ran;
	int cpu;

	if (test_tsk_need_resched(p) || p->policy == SCHED_BATCH)
		return false;

	/*
	 * The slice as the pick would see it, after update_curr_desktop():
	 * less what @p ran since the last update. exec_start is in the task
	 * clock, which leaves out IRQ and steal time, so count the task
	 * clock up to the rq's last clock update, and the CPU's clock since.
	 * The two rq clocks may be read from either side of an update made
	 * meanwhile, off by that update, and on 32-bit the u64 reads may
	 * tear: the tick or hrtick still ends the slice.
	 */
	ran = max_t(s64, READ_ONCE(rq->clock_task) - READ_ONCE(p->se.exec_start), 0) +
	      max_t(s64, sched_clock_cpu(cpu_of(rq)) - READ_ONCE(rq->clock), 0);
	if (READ_ONCE(p->dt.time_slice) - ran < (s64)DESKTOP_RESCHED_NS)
		return false;

	if (READ_ONCE(dq->best_key) <= key || READ_ONCE(rq->dt.local.entries))
		return false;

	/* Off a CPU no longer preferred, schedule() may push @p away */
	if (!cpu_preferred(cpu_of(rq)))
		return false;
	/* Core scheduling takes no task from another core's queue */
	if (sched_core_enabled(rq))
		return true;

	for_each_cpu(cpu, cpu_online_mask) {
		struct desktop_rq *sq = desktop_rq_of(cpu_rq(cpu));

		if (sq != dq && READ_ONCE(sq->best_key) < key)
			return false;
	}
	return true;
}

/*
 * Give @p, on its own CPU, the yielding task's deadline if it is earlier,
 * and give the yielding task a new slice and a later deadline. Both rqs
 * are locked.
 */
static bool yield_to_task_desktop(struct rq *rq, struct task_struct *p)
{
	struct task_struct *curr = rq->donor;
	struct rq *p_rq = task_rq(p);

	if (!task_on_rq_queued(p))
		return false;

	update_rq_clock(rq);
	update_curr_desktop(rq);
	update_niffies(rq);

	if (p->dt.deadline > curr->dt.deadline) {
		bool queued = skiplist_node_queued(&p->dt.node);

		if (queued)
			__dequeue_desktop(p_rq, p);
		p->dt.deadline = curr->dt.deadline;
		if (queued)
			__enqueue_desktop(p_rq, p);
	}
	desktop_slice_expired(rq, curr);

	return true;
}

/*
 * A nice value changed: move the deadline by the change in its offset, as
 * MuQSS does in adjust_deadline(), so that the task neither keeps the
 * deadline of its old nice value until its slice runs out nor loses its
 * place. Called with @p off the queue.
 */
static void reweight_task_desktop(struct rq *rq, struct task_struct *p)
{
	u64 diff = desktop_deadline_diff(p);

	p->dt.deadline += diff - p->dt.deadline_diff;
	p->dt.deadline_diff = diff;
}

static void prio_changed_desktop(struct rq *rq, struct task_struct *p, u64 oldprio)
{
	if (!task_on_rq_queued(p))
		return;

	if (task_current_donor(rq, p)) {
		if (p->prio > oldprio)
			resched_curr(rq);
	} else {
		wakeup_preempt_desktop(rq, p, 0);
	}
}

/*
 * From another class, for example a real-time task deboosted: it keeps the
 * deadline it had, so one that has waited long goes first, as a task that
 * has slept long does.
 */
static void switched_to_desktop(struct rq *rq, struct task_struct *p)
{
	if (task_on_rq_queued(p) && !task_current_donor(rq, p))
		wakeup_preempt_desktop(rq, p, 0);
}

/*
 * As MuQSS: a child shares its parent's slice, and its deadline, so the
 * slices pending on the system do not grow with forks. If the parent has
 * too little left to share, it is rescheduled, and the child gets a slice
 * and deadline of its own. A child of a task in another class gets one too.
 */
static void task_fork_desktop(struct task_struct *p)
{
	struct task_struct *parent = current;
	struct rq *rq = this_rq();
	struct rq_flags rf;

	rq_lock(rq, &rf);
	update_rq_clock(rq);
	update_niffies(rq);

	if (parent->sched_class == &desktop_sched_class &&
	    task_current_donor(rq, parent)) {
		update_curr_desktop(rq);
		parent->dt.time_slice /= 2;
		/*
		 * Not rescheduled here, in the middle of the fork, which a
		 * governor switch waits for: wakeup_preempt_desktop() does it
		 * when the child is woken here, and the child runs first.
		 */
		if (parent->dt.time_slice < DESKTOP_RESCHED_NS) {
			desktop_slice_expired(rq, p);
		} else {
			p->dt.time_slice = parent->dt.time_slice;
			p->dt.deadline = parent->dt.deadline;
			p->dt.deadline_diff = parent->dt.deadline_diff;
		}
	} else {
		desktop_slice_expired(rq, p);
	}

	rq_unlock(rq, &rf);
}

static unsigned int get_rr_interval_desktop(struct rq *rq, struct task_struct *p)
{
	return NS_TO_JIFFIES(desktop_task_slice(p));
}

/*
 * The utilization a CPU's frequency is chosen from: the higher of the sum
 * of its queued tasks' and of the time it spent running desktop tasks.
 * The first follows a task that moves; the second keeps a CPU whose tasks
 * sleep from dropping at once to the lowest frequency, as fair's sum keeps
 * the utilization of its blocked tasks, decaying. As with fair, the sum of
 * the queued tasks' estimated utilization counts too: a task that waits
 * long between activations, as a game's thread for the GPU, has its
 * utilization decay while it sleeps, but not what it is estimated to need.
 */
static unsigned long __cpu_util_desktop(int cpu, bool boost)
{
	struct rq *rq = cpu_rq(cpu);
	unsigned long util = max(READ_ONCE(rq->avg_gov.util_avg),
				 READ_ONCE(rq->dt.util_avg));

	if (boost)
		util = max(util, READ_ONCE(rq->avg_gov.runnable_avg));
	if (sched_feat(UTIL_EST))
		util = max_t(unsigned long, util, READ_ONCE(rq->dt.util_est));

	return min(util, arch_scale_cpu_capacity(cpu));
}

unsigned long cpu_util_desktop(int cpu)
{
	return __cpu_util_desktop(cpu, false);
}

/*
 * For the frequency, as cpu_util_cfs_boost(): a CPU with desktop tasks
 * waiting to run counts the time they have been runnable, so that it
 * runs faster rather than let them wait.
 */
unsigned long cpu_util_desktop_boost(int cpu)
{
	return __cpu_util_desktop(cpu, true);
}

/*
 * The utilisation of an idle CPU is only updated when it runs again, yet
 * schedutil takes the highest of a frequency domain's CPUs. Fair's NOHZ
 * balancing decays the signals of idle CPUs; there is none here, so the
 * tick, through the balance_trigger op, does it instead, every 32ms at
 * most, for the CPUs whose lock it can take without waiting.
 */
static unsigned long desktop_next_decay = INITIAL_JIFFIES;

/*
 * An idle CPU takes tasks from others only when it schedules, and one
 * with nothing queued does not even pick when woken (the SM_IDLE short
 * cut in __schedule()). So a CPU that found no task to take, as the
 * queue it would have taken one from was locked, idles while tasks wait
 * there; and so does one a waiting task was allowed to run on by an
 * affinity change. MuQSS wakes an idle CPU when a task is preempted
 * (resched_suitable_idle()), for its pick to take one. Here, that is done
 * only in a group sharing a queue, see desktop_kick_idle(); across queues,
 * push one instead: from the tick, outside of the rq lock, move the first
 * of the first few tasks waiting here that may run on an idle CPU to the
 * closest such CPU.
 */
static void desktop_push_idle(struct rq *rq)
{
	struct cpumask *mask = this_cpu_cpumask_var_ptr(desktop_select_mask);
	struct skiplist *queues[2] = { };
	struct task_struct *p = NULL;
	struct skiplist_node *node;
	struct rq *src, *dst;
	unsigned long flags;
	int cpu = -1, i, q;

	if (cpumask_empty(&desktop_idle_mask))
		return;

	local_irq_save(flags);

	raw_spin_rq_lock(rq);
	/*
	 * The queue a group shares is pushed from by its first online CPU
	 * only, and may have tasks queued for its other CPUs; each CPU pushes
	 * from its local queue.
	 */
	if (!rq_share(rq) ||
	    cpu_of(rq) == cpumask_first_and(sched_rqshare_group(cpu_of(rq)),
					    cpu_online_mask))
		queues[0] = &desktop_rq_of(rq)->queue;
	queues[1] = &rq->dt.local;
	for (q = 0; q < 2 && cpu < 0; q++) {
		if (!queues[q])
			continue;
		for (node = skiplist_first(queues[q]), i = 0;
		     node && node != &queues[q]->head && i < 4;
		     node = node->next[0], i++) {
			p = desktop_task_of(node);
			if (!desktop_can_take(task_rq(p), p, cpu_of(rq)))
				continue;
			if (cpumask_and(mask, p->cpus_ptr, &desktop_idle_mask) &&
			    cpumask_and(mask, mask, cpu_preferred_mask)) {
				cpu = desktop_best_idle_cpu(cpu_of(rq), mask);
				if (cpu >= 0)
					break;
			}
		}
	}
	if (cpu >= 0) {
		src = task_rq(p);
		get_task_struct(p);
	}
	raw_spin_rq_unlock(rq);

	if (cpu < 0)
		goto out;

	dst = cpu_rq(cpu);
	double_rq_lock(src, dst);
	update_rq_clock(src);
	update_rq_clock(dst);
	/* Still queued on @src, and @cpu allowed, preferred and idle? */
	if (src != dst && task_rq(p) == src &&
	    skiplist_node_queued(&p->dt.node) &&
	    desktop_can_take(src, p, cpu) && cpu_preferred(cpu) &&
	    !dst->nr_running && sched_core_cookie_match(dst, p)) {
		struct desktop_rq *src_dq = desktop_rq_of(src);
		struct desktop_rq *dst_dq = desktop_rq_of(dst);

		update_niffies(src);
		update_niffies(dst);
		if (src_dq->niffies > dst_dq->niffies)
			dst_dq->niffies = src_dq->niffies;
		else
			src_dq->niffies = dst_dq->niffies;
		deactivate_task(src, p, DEQUEUE_NOCLOCK);
		set_task_cpu(p, cpu);
		activate_task(dst, p, ENQUEUE_NOCLOCK);
		wakeup_preempt(dst, p, 0);
	}
	double_rq_unlock(src, dst);
	put_task_struct(p);
out:
	local_irq_restore(flags);
}

void desktop_balance_trigger(struct rq *rq)
{
	unsigned long next = READ_ONCE(desktop_next_decay);
	int cpu;

	desktop_push_idle(rq);

	if (time_before(jiffies, next) ||
	    cmpxchg(&desktop_next_decay, next,
		    jiffies + msecs_to_jiffies(32)) != next)
		return;

	for_each_cpu(cpu, &desktop_idle_mask) {
		struct rq *idle_rq = cpu_rq(cpu);
		struct rq_flags rf;

		if (idle_rq == rq || !raw_spin_rq_trylock(idle_rq))
			continue;
		rq_pin_lock(idle_rq, &rf);
		update_rq_clock(idle_rq);
		update_other_load_avgs(idle_rq);
		rq_unpin_lock(idle_rq, &rf);
		raw_spin_rq_unlock(idle_rq);
	}
}

/*
 * A task's desktop state, reset at fork, before task_fork() sets it from
 * its parent's, and by a switch to the desktop governor, before
 * init_desktop_task_switch() starts it afresh. A task that never comes to
 * the desktop class through either, as a real-time task forked by a
 * real-time task, starts with its slice used up, so its first deadline is
 * set when it first stops running.
 */
void init_desktop_task(struct task_struct *p)
{
	skiplist_node_init(&p->dt.node);
	/* dup_task_struct() copied the parent's */
	p->dt.on_rq = false;
	p->dt.deadline = 0;
	p->dt.deadline_diff = 0;
	p->dt.time_slice = 0;
	p->dt.util = 0;
	p->dt.util_est = 0;
}

/*
 * The last step of a switch to the desktop governor, for every task, with
 * its rq locked and its clock updated: a new slice and a deadline from now.
 * The task's utilization carries on from fair's. A sleeping task's was last
 * updated by its cfs_rq's clock, which is behind the rq's by the time its
 * group was throttled: it is decayed by that much more at its next wakeup,
 * once.
 */
void init_desktop_task_switch(struct task_struct *p)
{
	struct rq *rq = task_rq(p);

	lockdep_assert_rq_held(rq);

	update_niffies(rq);
	desktop_slice_expired(rq, p);
}

/*
 * The last fork-time step, once the new task has a CPU, whose rq is locked:
 * its utilization starts afresh, rather than as a copy of its parent's,
 * at half of the CPU's spare capacity, as fair's
 * post_init_entity_util_avg() starts a task on an idle cfs_rq, and so at
 * most what fair would give it. Its estimate starts at 0, and it is
 * brought up to date from its first enqueue on.
 */
void init_desktop_task_new(struct task_struct *p)
{
	struct sched_avg *sa = &p->se.avg;
	struct rq *rq = task_rq(p);
	long cap;

	lockdep_assert_rq_held(rq);

	cap = ((long)arch_scale_cpu_capacity(cpu_of(rq)) -
	       (long)cpu_util_desktop(cpu_of(rq))) / 2;
	memset(sa, 0, sizeof(*sa));
	/* The sums are what ___update_load_avg() derives the averages from */
	sa->load_avg = scale_load_down(p->se.load.weight);
	sa->load_sum = get_pelt_divider(sa);
	if (cap > 0) {
		sa->util_avg = cap;
		sa->util_sum = sa->util_avg * get_pelt_divider(sa);
		sa->runnable_avg = sa->util_avg;
		sa->runnable_sum = sa->runnable_avg * get_pelt_divider(sa);
	}
}

u64 task_slice_desktop(struct task_struct *p)
{
	return desktop_task_slice(p);
}

/* For core scheduling: whether @a is to run after @b */
bool desktop_prio_less(const struct task_struct *a, const struct task_struct *b,
		       bool in_fi)
{
	return desktop_key(a) > desktop_key(b);
}

#ifdef CONFIG_FAIR_GROUP_SCHED
/*
 * There is no group scheduling: the tasks of all groups are scheduled as
 * one. A group's weight, idle setting and bandwidth limit are kept, for
 * reading them back, and for an autogroup's nice value to be set, but have
 * no effect. A group gets no fair state (tg->cfs_rq stays NULL), only
 * fair's defaults for these, so that its cgroup files read and take writes
 * as they do under the server governor.
 */
int sched_group_alloc_desktop(struct task_group *tg, struct task_group *parent)
{
	tg->shares = NICE_0_LOAD;
#ifdef CONFIG_CFS_BANDWIDTH
	raw_spin_lock_init(&tg->cfs_bandwidth.lock);
	tg->cfs_bandwidth.period = us_to_ktime(default_bw_period_us());
	tg->cfs_bandwidth.quota = RUNTIME_INF;
	tg->cfs_bandwidth.hierarchical_quota =
		parent->cfs_bandwidth.hierarchical_quota;
#endif
	return 1;
}

int sched_group_set_shares_desktop(struct task_group *tg, unsigned long shares)
{
	if (tg == &root_task_group)
		return -EINVAL;

	WRITE_ONCE(tg->shares, clamp(shares, scale_load(MIN_SHARES),
				     scale_load(MAX_SHARES)));
	return 0;
}

int sched_group_set_idle_desktop(struct task_group *tg, long idle)
{
	if (tg == &root_task_group)
		return -EINVAL;
	if (idle < 0 || idle > 1)
		return -EINVAL;

	WRITE_ONCE(tg->idle, idle);
	return 0;
}
#endif

#ifdef CONFIG_CFS_BANDWIDTH
void sched_group_set_bandwidth_desktop(struct task_group *tg, u64 period,
				       u64 quota, u64 burst)
{
	struct cfs_bandwidth *cfs_b = &tg->cfs_bandwidth;

	guard(raw_spinlock_irq)(&cfs_b->lock);
	cfs_b->period = ns_to_ktime(period);
	cfs_b->quota = quota;
	cfs_b->burst = burst;
}
#endif

void __init init_desktop_rq(struct rq *rq)
{
	zalloc_cpumask_var_node(&per_cpu(desktop_select_mask, cpu_of(rq)),
				GFP_KERNEL, cpu_to_node(cpu_of(rq)));
	zalloc_cpumask_var_node(&per_cpu(desktop_avail_mask, cpu_of(rq)),
				GFP_KERNEL, cpu_to_node(cpu_of(rq)));
	skiplist_init(&rq->dt.queue);
	skiplist_init(&rq->dt.local);
	rq->dt.best_key = U64_MAX;
	rq->dt.last_jiffy = jiffies;
}

DEFINE_SCHED_CLASS(desktop) = {
#ifdef CONFIG_UCLAMP_TASK
	.uclamp_enabled		= 1,
#endif
	.enqueue_task		= enqueue_task_desktop,
	.dequeue_task		= dequeue_task_desktop,
	.yield_task		= yield_task_desktop,
	.yield_to_task		= yield_to_task_desktop,
	.wakeup_preempt		= wakeup_preempt_desktop,
	.pick_task		= pick_task_desktop,
	.put_prev_task		= put_prev_task_desktop,
	.set_next_task		= set_next_task_desktop,
	.task_tick		= task_tick_desktop,
	.select_task_rq		= select_task_rq_desktop,
	.migrate_task_rq	= migrate_task_rq_desktop,
	.set_cpus_allowed	= set_cpus_allowed_common,
	.rq_offline		= rq_offline_desktop,
	.task_fork		= task_fork_desktop,
	.reweight_task		= reweight_task_desktop,
	.prio_changed		= prio_changed_desktop,
	.switched_to		= switched_to_desktop,
	.get_rr_interval	= get_rr_interval_desktop,
	.update_curr		= update_curr_desktop,
};
