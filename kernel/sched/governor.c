// SPDX-License-Identifier: GPL-2.0
/*
 * Scheduler governors: the class that runs SCHED_{NORMAL,BATCH,IDLE} tasks,
 * and the ops core calls it through. See DECLARE_SCHED_GOV_OP() in sched.h.
 */

/*
 * Each op's static call, pointing at the default governor's function, and
 * a check that the op's entry in gov_ops.h has that function's type.
 */
#define SCHED_GOV_OP(op, ret, params, args)				\
	DEFINE_STATIC_CALL(sched_gov_##op, sched_gov_default(op));	\
	static_assert(__same_type(&sched_gov_default(op), ret (*)params));
#include "gov_ops.h"

/* EEVDF, in fair_sched_class */
static const struct sched_governor sched_gov_server_governor = {
	.name	= "server",
	.class	= &sched_gov_server_class,
	.ops	= {
#define SCHED_GOV_OP(op, ret, params, args)	.op = sched_gov_server_##op,
#include "gov_ops.h"
	},
	.init_task_switch	= init_fair_task_switch,
};

#ifdef CONFIG_SCHED_GOV_DESKTOP
/* MuQSS, in desktop_sched_class */
static const struct sched_governor sched_gov_desktop_governor = {
	.name	= "desktop",
	.class	= &sched_gov_desktop_class,
	.ops	= {
#define SCHED_GOV_OP(op, ret, params, args)	.op = sched_gov_desktop_##op,
#include "gov_ops.h"
	},
	.init_task_switch	= init_desktop_task_switch,
	.activate		= desktop_activate,
	.init_task_new_switch	= init_desktop_task_switch,
#ifdef CONFIG_SCHED_RQSHARE
	.share_mask		= desktop_share_mask,
#endif
};
#endif

/* The governors built in */
static const struct sched_governor *const sched_governors[] = {
	&sched_gov_server_governor,
#ifdef CONFIG_SCHED_GOV_DESKTOP
	&sched_gov_desktop_governor,
#endif
};

/* Bumped by each switch, see sched_gov_task_stale() */
unsigned int sched_gov_seq;

/* Whether @class is a governor's, active or not */
bool sched_class_is_gov(const struct sched_class *class)
{
	return sched_class_in_gov_region(class);
}

/*
 * The active governor, and its class for sched_gov_class(). A switch changes
 * both with every CPU stopped.
 */
static const struct sched_governor *sched_gov_cur = &sched_gov_default(governor);
const struct sched_class *sched_gov_cur_class __read_mostly = &sched_gov_default(class);

/* Serializes governor switches */
static DEFINE_MUTEX(sched_gov_mutex);

#ifdef CONFIG_SCHED_RQSHARE
/* How the runqueues of the governor being switched to share locks, if any */
static sched_rqshare_mask_f sched_gov_share_mask;
#endif

/*
 * The forwarders: one per op, calling the active governor's function for
 * it. A switch points every op at its forwarder before it changes the
 * active governor, and at the new governor's function after: a static
 * call update is not atomic across all the ops, so in between, every op
 * must call the same governor as all the others.
 */
#define SCHED_GOV_OP(op, ret, params, args)				\
	static ret sched_gov_fwd_##op params				\
	{								\
		return READ_ONCE(sched_gov_cur)->ops.op args;		\
	}
#include "gov_ops.h"

static void sched_gov_call_fwds(void)
{
#define SCHED_GOV_OP(op, ret, params, args)				\
	static_call_update(sched_gov_##op, &sched_gov_fwd_##op);
#include "gov_ops.h"
}

static void sched_gov_call_ops(const struct sched_governor *gov)
{
#define SCHED_GOV_OP(op, ret, params, args)				\
	static_call_update(sched_gov_##op, gov->ops.op);
#include "gov_ops.h"
}

#ifdef CONFIG_FAIR_GROUP_SCHED
/*
 * Whether a task group in the way of a switch exists: a live one other
 * than the root and the live autogroups, which a switch rebuilds. Only
 * fair groups hold governor state. Exact with every CPU stopped.
 */
static bool sched_gov_tgs_exist(void)
{
	return sched_gov_tgs_in_the_way();
}

/*
 * The governor a group is for: the active one, read after the group is
 * counted, so that no switch can come in between until the group is live
 * (see sched_gov_tgs).
 */
void sched_gov_tg_created(struct task_group *tg)
{
	tg->gov_counted = true;
	atomic_inc(&sched_gov_tgs);
	/* Pairs with stop_machine() between the count check and the flip */
	smp_mb__after_atomic();
	tg->gov = READ_ONCE(sched_gov_cur);
}

void sched_gov_tg_uncount(struct task_group *tg)
{
	if (tg->gov_counted) {
		tg->gov_counted = false;
		atomic_dec(&sched_gov_tgs);
	}
}

void sched_gov_unregister_tg(struct task_group *tg)
{
	sched_gov_check_tg(tg);
	tg->gov->ops.unregister_tg(tg);
}

void sched_gov_free_tg(struct task_group *tg)
{
	sched_gov_check_tg(tg);
	tg->gov->ops.free_tg(tg);
}
#else
static bool sched_gov_tgs_exist(void) { return false; }
#endif

/*
 * Reset @p's governor state for @new as for a new task, but for the steps
 * wake_up_new_task() still has to run when @p is new and not woken yet.
 */
static void sched_gov_init_switched_task(struct task_struct *p,
					 const struct sched_governor *new,
					 bool woken)
{
	/* Before set_task_rq(), which finds the group's runqueues */
	autogroup_switch_task(p);
	new->ops.init_task(p);
	new->ops.init_task_fork(p);
	set_task_rq(p, task_cpu(p));
	if (woken)
		new->init_task_switch(p);
}

/*
 * Move @p from @old to @new. A task in @old's class changes class, which
 * takes it out of @old through switched_from() and into @new through
 * switched_to(); the state of other tasks is reset all the same, for the
 * time they come into the governor.
 */
static void sched_gov_switch_task(struct task_struct *p,
				  const struct sched_governor *old,
				  const struct sched_governor *new)
{
	struct rq_flags rf;
	struct rq *rq;

	/*
	 * Not stale from here on, see sched_gov_task_stale(): first, as the
	 * class change below must call the old class' switching_from() and
	 * switched_from(). The idle tasks are never in a governor, but get
	 * stamped too.
	 */
	sched_gov_stamp_task(p);
	if (p->sched_class == &idle_sched_class)
		return;

	rq = task_rq_lock(p, &rf);
	update_rq_clock(rq);

	if (READ_ONCE(p->__state) == TASK_NEW) {
		/*
		 * Past sched_post_fork(): neither queued nor attached. Redo what
		 * sched_cgroup_fork() did for the class, and leave the rest to
		 * wake_up_new_task().
		 */
		sched_gov_init_switched_task(p, new, false);
		if (p->sched_class == old->class) {
			p->sched_class = new->class;
			if (new->init_task_new_switch)
				new->init_task_new_switch(p);
			else if (p->sched_class->task_fork)
				p->sched_class->task_fork(p);
		}
	} else if (p->sched_class == old->class) {
		scoped_guard (sched_change, p, DEQUEUE_CLASS | DEQUEUE_SAVE |
					       DEQUEUE_MOVE | DEQUEUE_NOCLOCK) {
			p->sched_class = new->class;
			sched_gov_init_switched_task(p, new, true);
		}
	} else {
		sched_gov_init_switched_task(p, new, true);
	}

	/*
	 * For classes whose switched_*() hooks queue balance callbacks. The
	 * only one the server governor can find here is balance_push() on an
	 * offline CPU's rq, which puts itself back and does nothing when it
	 * is not that CPU's.
	 */
	__balance_callbacks(rq, &rf);
	task_rq_unlock(rq, p, &rf);
}

/*
 * The switch proper, on one CPU with all the others stopped: no CPU is
 * inside a scheduler operation, and no task runs but the stoppers, so
 * sched_tasks can be walked without its lock (see there). Without SMP,
 * stop_machine() runs this in the switching task itself, with IRQs
 * disabled: that task is walked while it runs, which sched_change handles
 * as for sched_setscheduler() on itself.
 */
static int sched_gov_switch_stopped(void *data)
{
	const struct sched_governor *old = sched_gov_cur, *new = data;
	struct sched_tasks_node *pos;
	bool unshare;

	if (sched_gov_tgs_exist())
		return -EBUSY;
	/* An autogroup dropped its last reference before it was prepared */
	if (!autogroup_switch_ready())
		return -EAGAIN;
	/* Forks between sched_fork() and sched_post_fork() are not listed */
	if (sched_gov_forks_in_progress())
		return -EAGAIN;

	WRITE_ONCE(sched_gov_cur, new);
	WRITE_ONCE(sched_gov_cur_class, new->class);
	WRITE_ONCE(sched_gov_seq, sched_gov_seq + 1);
	/*
	 * A governor's runqueues share locks from before its tasks come in to
	 * after they have left; a switch to the active governor keeps them as
	 * they are. Only one governor shares them, so @old and @new never both
	 * do.
	 */
	unshare = new != old && sched_rqshare_applied();
#ifdef CONFIG_SCHED_RQSHARE
	WARN_ON_ONCE(unshare && sched_gov_share_mask);
	if (new != old && sched_gov_share_mask)
		sched_rqshare_apply(sched_gov_share_mask);
#endif
	if (new->activate)
		new->activate();
	autogroup_switch_graft();

	list_for_each_entry(pos, &sched_tasks, node) {
		if (pos->cursor)
			continue;
		sched_gov_switch_task(container_of(pos, struct task_struct,
						   sched_tasks_node), old, new);
		touch_nmi_watchdog();
	}

	if (unshare)
		sched_rqshare_remove();

	return 0;
}

#ifdef CONFIG_SCHED_RQSHARE
/* Take @p off its queue, or put it back on, if queued in @class */
static void sched_gov_requeue_task(struct task_struct *p,
				   const struct sched_class *class, bool off)
{
	struct rq_flags rf;
	struct rq *rq;

	/* With every CPU stopped, no task is queued or dequeued meanwhile */
	if (p->sched_class != class || !task_on_rq_queued(p))
		return;
	rq = task_rq_lock(p, &rf);
	/* Every CPU runs its stopper */
	WARN_ON_ONCE(task_current(rq, p));
	update_rq_clock(rq);
	if (off)
		dequeue_task(rq, p, DEQUEUE_SAVE | DEQUEUE_MOVE | DEQUEUE_NOCLOCK);
	else
		enqueue_task(rq, p, ENQUEUE_RESTORE | ENQUEUE_MOVE | ENQUEUE_NOCLOCK);
	task_rq_unlock(rq, p, &rf);
}

/* Take every task queued in @class off its queue, or put it back on */
static void sched_gov_requeue_all(const struct sched_class *class, bool off)
{
	struct sched_tasks_node *pos;

	list_for_each_entry(pos, &sched_tasks, node) {
		if (!pos->cursor)
			sched_gov_requeue_task(container_of(pos, struct task_struct,
							    sched_tasks_node),
					       class, off);
		touch_nmi_watchdog();
	}
}

/*
 * The regrouping proper, with every CPU stopped: no task runs but the
 * stoppers, so the active governor's runnable tasks are all on its
 * queues, and no rq lock is held. Take them off, have the runqueues share
 * locks as @data says, and queue them again, on the queues of their CPUs
 * as now grouped. They keep their deadlines, slices and the rest. A task
 * not queued is in none of the governor's queues, and comes in through
 * the regrouped ones when woken: forks in progress need not be waited for.
 */
static int sched_gov_reshare_stopped(void *data)
{
	const struct sched_class *class = sched_gov_cur->class;
	sched_rqshare_mask_f mask = data;

	sched_gov_requeue_all(class, true);
	if (mask)
		sched_rqshare_apply(mask);
	else
		sched_rqshare_remove();
	if (sched_gov_cur->activate)
		sched_gov_cur->activate();
	sched_gov_requeue_all(class, false);
	return 0;
}

/*
 * sched_gov_reshare - regroup the runqueues as the active governor now asks
 *
 * For a governor whose share_mask() changed, which passes its share_mask:
 * while it is the active governor, ask it again and have the runqueues
 * share locks as it says at once, with the tasks queued moved to the
 * queues of the new groups. While another governor is active, do nothing:
 * the next switch to it asks. Fails with -EBUSY if the runqueues are to
 * share locks while core scheduling is in use.
 */
int sched_gov_reshare(sched_rqshare_mask_f (*share_mask)(void))
{
	sched_rqshare_mask_f mask;
	int ret = 0;

	/* As for a switch: sched_ext changes classes too */
	scx_enable_lock();
	mutex_lock(&sched_gov_mutex);
	if (sched_gov_cur->share_mask != share_mask)
		goto unlock;

	sched_rqshare_lock();
	mask = share_mask();
	if (mask && sched_rqshare_core_in_use()) {
		pr_info("sched: core scheduling in use, %s shares no runqueues\n",
			sched_gov_cur->name);
		ret = -EBUSY;
	} else {
		if (mask)
			sched_rqshare_enable();
		cpus_read_lock();
		ret = stop_machine_cpuslocked(sched_gov_reshare_stopped,
					      (void *)mask, NULL);
		cpus_read_unlock();
		if (!sched_rqshare_applied())
			sched_rqshare_disable();
	}
	sched_rqshare_unlock();
unlock:
	mutex_unlock(&sched_gov_mutex);
	scx_enable_unlock();
	return ret;
}
#endif

/*
 * The fork gate. A switch goes through only while no fork is between
 * sched_fork() and sched_post_fork(), and enough forks can keep that from
 * ever being so. While a switch tries, new forks therefore wait for it in
 * sched_gov_fork_begin(), before they are counted, and the count drains.
 * Each waits for the switch it found going on only, not for any that
 * follows (sched_gov_fork_gate_seq). Kernel threads do not wait: the
 * switch may itself need one forked (a kworker that memory reclaim waits
 * for, say), and it just tries again past their few forks. The wait is
 * killable: a fork killed while it waits fails with -EINTR, uncounted.
 *
 * The gate only gets the switch through. What keeps it from going through
 * while a fork is in progress is still the count, read with every CPU
 * stopped: a fork that just missed the gate closing is either counted or
 * starts after the switch, so the fast path needs no barrier.
 */
DEFINE_STATIC_KEY_FALSE(sched_gov_fork_gate);
static DECLARE_WAIT_QUEUE_HEAD(sched_gov_fork_wq);
/* Bumped as the gate opens; written only under sched_gov_mutex */
static unsigned long sched_gov_fork_gate_seq;

int __cold sched_gov_fork_wait(void)
{
	unsigned long seq;

	if (current->flags & PF_KTHREAD)
		return 0;
	seq = READ_ONCE(sched_gov_fork_gate_seq);
	/* Pairs with the smp_wmb() in sched_gov_fork_gate_open() */
	smp_rmb();
	if (!static_key_enabled(&sched_gov_fork_gate))
		return 0;
	if (wait_event_killable(sched_gov_fork_wq,
				READ_ONCE(sched_gov_fork_gate_seq) != seq))
		return -EINTR;
	return 0;
}

static void sched_gov_fork_gate_close(void)
{
	static_branch_enable_cpuslocked(&sched_gov_fork_gate);
}

static void sched_gov_fork_gate_open(void)
{
	static_branch_disable_cpuslocked(&sched_gov_fork_gate);
	/* A fork that sees the new seq sees the gate open, or a later switch's */
	smp_wmb();
	WRITE_ONCE(sched_gov_fork_gate_seq, sched_gov_fork_gate_seq + 1);
	wake_up_all(&sched_gov_fork_wq);
}

/* How often, and how long apart, to try again while forks are in progress */
#define SCHED_GOV_SWITCH_TRIES		100
#define SCHED_GOV_SWITCH_WAIT_MS	10

/*
 * sched_gov_switch - make @gov the active governor
 *
 * Every task's governor state is reset, as for a new task, with its user
 * set parameters (nice, slice, ...) applied again; this holds for a switch
 * to the active governor too. The governors' per-CPU state is not reset.
 * Live autogroups get new task groups, for @gov. Fails with -EBUSY while
 * a task group other than the root and the autogroups exists, if forks
 * already in progress, or kernel threads' forks, never stop long enough,
 * or if autogroups keep changing, and with -ENOMEM. New user forks wait
 * while it tries.
 */
static int sched_gov_switch(const struct sched_governor *gov)
{
	int ret, tries = 0;

	/* A BPF scheduler being enabled or disabled also changes classes */
	scx_enable_lock();
	mutex_lock(&sched_gov_mutex);
	/* Keep live autogroups as they are */
	sched_gov_tg_write_lock();
	/* Checked again with every CPU stopped; spare the CPUs a stop for it */
	if (sched_gov_tgs_exist()) {
		ret = -EBUSY;
		goto unlock;
	}

	sched_gov_call_fwds();
#ifdef CONFIG_SCHED_RQSHARE
	/* Core scheduling and runqueues sharing locks exclude each other */
	sched_rqshare_lock();
	/* Asked once: what it says may change meanwhile */
	sched_gov_share_mask = gov != sched_gov_cur && gov->share_mask ?
			       gov->share_mask() : NULL;
	if (sched_gov_share_mask && sched_rqshare_core_in_use()) {
		pr_info("sched: core scheduling in use, %s shares no runqueues\n",
			gov->name);
		sched_gov_share_mask = NULL;
	}
	if (sched_gov_share_mask)
		sched_rqshare_enable();
#endif
	/*
	 * CPU hotplug waits for the switch, from before the gate closes to
	 * after it opens: a hotplug that starts in between would otherwise
	 * hold up the next stop_machine(), and every user fork with it, for
	 * as long as it takes.
	 */
	cpus_read_lock();
	/* New forks wait until the switch is over, the ones on drain */
	sched_gov_fork_gate_close();
	do {
		if (tries)
			msleep(SCHED_GOV_SWITCH_WAIT_MS);
		/* Likewise, and only stop the CPUs while no fork seems to be on */
		if (sched_gov_tgs_exist()) {
			ret = -EBUSY;
			break;
		}
		if (sched_gov_forks_in_progress()) {
			ret = -EAGAIN;
			continue;
		}
		/* Each live autogroup gets a group for @gov, before the stop */
		ret = autogroup_switch_prepare(gov);
		if (ret)
			break;
		ret = stop_machine_cpuslocked(sched_gov_switch_stopped,
					      (void *)gov, NULL);
		if (!ret)
			break;
		autogroup_switch_finish(false);
	} while (ret == -EAGAIN && ++tries < SCHED_GOV_SWITCH_TRIES);
	sched_gov_fork_gate_open();
	cpus_read_unlock();
	/* Forks need not wait for the old autogroups' groups to be freed */
	if (!ret)
		autogroup_switch_finish(true);
	sched_gov_call_ops(sched_gov_cur);
	/* After a switch away, or one that failed */
	if (!sched_rqshare_applied())
		sched_rqshare_disable();
#ifdef CONFIG_SCHED_RQSHARE
	sched_rqshare_unlock();
#endif
unlock:
	sched_gov_tg_write_unlock();
	mutex_unlock(&sched_gov_mutex);
	scx_enable_unlock();

	if (ret == -EAGAIN) {
		pr_info("sched: governor switch to %s: forks or autogroups kept changing\n",
			gov->name);
		ret = -EBUSY;
	} else if (ret == -EBUSY) {
		pr_info("sched: governor switch to %s: task groups exist\n", gov->name);
	} else if (!ret) {
		pr_info("sched: governor %s\n", gov->name);
	}
	return ret;
}

static const struct sched_governor *sched_gov_find(const char *name)
{
	for (int i = 0; i < ARRAY_SIZE(sched_governors); i++) {
		if (!strcmp(sched_governors[i]->name, name))
			return sched_governors[i];
	}
	return NULL;
}

/*
 * The governor to switch to at boot: sched_governor= on the command line,
 * else the default chosen in Kconfig. Every op starts out calling server,
 * which cannot fail; any other governor is switched to here, before user
 * space runs.
 */
#ifdef CONFIG_SCHED_GOV_DEFAULT_DESKTOP
# define SCHED_GOV_BOOT_DEFAULT		"desktop"
#else
# define SCHED_GOV_BOOT_DEFAULT		"server"
#endif
static char sched_gov_boot[16] __initdata;

static int __init sched_gov_setup(char *str)
{
	strscpy(sched_gov_boot, str);
	return 1;
}
__setup("sched_governor=", sched_gov_setup);

static int __init sched_gov_boot_switch(void)
{
	const struct sched_governor *gov = NULL;

	if (sched_gov_boot[0]) {
		gov = sched_gov_find(sched_gov_boot);
		if (!gov)
			pr_warn("sched: unknown governor '%s', using the default, %s\n",
				sched_gov_boot, SCHED_GOV_BOOT_DEFAULT);
	}
	if (!gov)
		gov = sched_gov_find(SCHED_GOV_BOOT_DEFAULT);
	if (gov != sched_gov_cur && sched_gov_switch(gov))
		pr_warn("sched: governor %s not honoured at boot, keeping %s\n",
			gov->name, sched_gov_cur->name);
	return 0;
}
core_initcall(sched_gov_boot_switch);

/*
 * /sys/kernel/debug/sched/governors lists the governors built in, the
 * active one in brackets. Writing a governor's name switches to it.
 */
static int sched_gov_show(struct seq_file *m, void *v)
{
	for (int i = 0; i < ARRAY_SIZE(sched_governors); i++) {
		const struct sched_governor *gov = sched_governors[i];

		if (i)
			seq_putc(m, ' ');
		if (gov == READ_ONCE(sched_gov_cur))
			seq_printf(m, "[%s]", gov->name);
		else
			seq_puts(m, gov->name);
	}
	seq_putc(m, '\n');
	return 0;
}

static ssize_t sched_gov_write(struct file *filp, const char __user *ubuf,
			       size_t cnt, loff_t *ppos)
{
	const struct sched_governor *gov;
	char buf[16];
	int ret;

	if (cnt >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, cnt))
		return -EFAULT;
	buf[cnt] = 0;

	gov = sched_gov_find(strstrip(buf));
	if (!gov)
		return -EINVAL;

	ret = sched_gov_switch(gov);
	if (ret)
		return ret;

	*ppos += cnt;
	return cnt;
}

static int sched_gov_open(struct inode *inode, struct file *filp)
{
	return single_open(filp, sched_gov_show, NULL);
}

static const struct file_operations sched_gov_fops = {
	.open		= sched_gov_open,
	.read		= seq_read,
	.write		= sched_gov_write,
	.llseek		= seq_lseek,
	.release	= single_release,
};

void __init sched_gov_debugfs_init(struct dentry *parent)
{
	debugfs_create_file("governors", 0644, parent, NULL, &sched_gov_fops);
#ifdef CONFIG_SCHED_GOV_DESKTOP
	desktop_debugfs_init(parent);
#endif
}
