// SPDX-License-Identifier: GPL-2.0

/*
 * Auto-group scheduling implementation:
 */

#include "autogroup.h"
#include "sched.h"

unsigned int __read_mostly sysctl_sched_autogroup_enabled = 1;
static struct autogroup autogroup_default;
static atomic_t autogroup_seq_nr;

#ifdef CONFIG_SYSCTL
static const struct ctl_table sched_autogroup_sysctls[] = {
	{
		.procname       = "sched_autogroup_enabled",
		.data           = &sysctl_sched_autogroup_enabled,
		.maxlen         = sizeof(unsigned int),
		.mode           = 0644,
		.proc_handler   = proc_dointvec_minmax,
		.extra1         = SYSCTL_ZERO,
		.extra2         = SYSCTL_ONE,
	},
};

static void __init sched_autogroup_sysctl_init(void)
{
	register_sysctl_init("kernel", sched_autogroup_sysctls);
}
#else /* !CONFIG_SYSCTL: */
#define sched_autogroup_sysctl_init() do { } while (0)
#endif /* !CONFIG_SYSCTL */

void __init autogroup_init(struct task_struct *init_task)
{
	autogroup_default.tg = &root_task_group;
	kref_init(&autogroup_default.kref);
	init_rwsem(&autogroup_default.lock);
	init_task->signal->autogroup = &autogroup_default;
	sched_autogroup_sysctl_init();
}

void autogroup_free(struct task_group *tg)
{
	kfree(tg->autogroup);
}

/*
 * Autogroup RT tasks are redirected to the root task group so we don't have
 * to move tasks around upon policy change, or flail around trying to
 * allocate bandwidth on the fly. A bandwidth exception in
 * __sched_setscheduler() allows the policy change to proceed.
 */
static void autogroup_rt_redirect(struct task_group *tg)
{
#ifdef CONFIG_RT_GROUP_SCHED
	free_rt_sched_group(tg);
	tg->rt_se = root_task_group.rt_se;
	tg->rt_rq = root_task_group.rt_rq;
#endif
}

/* Before the group is unregistered and freed: the RT state is the root's */
static void autogroup_rt_unlink(struct task_group *tg)
{
#ifdef CONFIG_RT_GROUP_SCHED
	tg->rt_se = NULL;
	tg->rt_rq = NULL;
#endif
}

static inline void autogroup_destroy(struct kref *kref)
{
	struct autogroup *ag = container_of(kref, struct autogroup, kref);

	autogroup_rt_unlink(ag->tg);
	sched_release_group(ag->tg);
	sched_destroy_group(ag->tg);
}

static inline void autogroup_kref_put(struct autogroup *ag)
{
	kref_put(&ag->kref, autogroup_destroy);
}

static inline struct autogroup *autogroup_kref_get(struct autogroup *ag)
{
	kref_get(&ag->kref);
	return ag;
}

static inline struct autogroup *autogroup_task_get(struct task_struct *p)
{
	struct autogroup *ag;
	unsigned long flags;

	if (!lock_task_sighand(p, &flags))
		return autogroup_kref_get(&autogroup_default);

	ag = autogroup_kref_get(p->signal->autogroup);
	unlock_task_sighand(p, &flags);

	return ag;
}

static inline struct autogroup *autogroup_create(void)
{
	struct autogroup *ag = kzalloc_obj(*ag);
	struct task_group *tg;

	if (!ag)
		goto out_fail;

	/* Keep a governor switch out until the group is live and counted */
	sched_gov_tg_read_lock();

	tg = sched_create_group(&root_task_group);
	if (IS_ERR(tg))
		goto out_unlock;

	kref_init(&ag->kref);
	init_rwsem(&ag->lock);
	ag->id = atomic_inc_return(&autogroup_seq_nr);
	ag->tg = tg;
	autogroup_rt_redirect(tg);
	tg->autogroup = ag;

	sched_online_group(tg, &root_task_group);
	/* A live autogroup is rebuilt by a switch, not in its way */
	sched_gov_tg_uncount(tg);
	sched_gov_tg_read_unlock();
	return ag;

out_unlock:
	sched_gov_tg_read_unlock();
	kfree(ag);
out_fail:
	if (printk_ratelimit()) {
		printk(KERN_WARNING "autogroup_create: %s failure.\n",
			ag ? "sched_create_group()" : "kzalloc()");
	}

	return autogroup_kref_get(&autogroup_default);
}

bool task_wants_autogroup(struct task_struct *p, struct task_group *tg)
{
	if (tg != &root_task_group)
		return false;
	/*
	 * If we race with autogroup_move_group() the caller can use the old
	 * value of signal->autogroup but in this case sched_move_task() will
	 * be called again before autogroup_kref_put().
	 *
	 * However, there is no way sched_autogroup_exit_task() could tell us
	 * to avoid autogroup->tg, so we abuse PF_EXITING flag for this case.
	 */
	if (p->flags & PF_EXITING)
		return false;

	return true;
}

void sched_autogroup_exit_task(struct task_struct *p)
{
	/*
	 * We are going to call exit_notify() and autogroup_move_group() can't
	 * see this thread after that: we can no longer use signal->autogroup.
	 * See the PF_EXITING check in task_wants_autogroup().
	 */
	sched_move_task(p, true);
}

static void
autogroup_move_group(struct task_struct *p, struct autogroup *ag)
{
	struct autogroup *prev;
	struct task_struct *t;
	unsigned long flags;

	if (WARN_ON_ONCE(!lock_task_sighand(p, &flags)))
		return;

	prev = p->signal->autogroup;
	if (prev == ag) {
		unlock_task_sighand(p, &flags);
		return;
	}

	p->signal->autogroup = autogroup_kref_get(ag);
	/*
	 * We can't avoid sched_move_task() after we changed signal->autogroup,
	 * this process can already run with task_group() == prev->tg or we can
	 * race with cgroup code which can read autogroup = prev under rq->lock.
	 * In the latter case for_each_thread() can not miss a migrating thread,
	 * cpu_cgroup_attach() must not be possible after cgroup_task_exit()
	 * and it can't be removed from thread list, we hold ->siglock.
	 *
	 * If an exiting thread was already removed from thread list we rely on
	 * sched_autogroup_exit_task().
	 */
	for_each_thread(p, t)
		sched_move_task(t, true);

	unlock_task_sighand(p, &flags);
	autogroup_kref_put(prev);
}

/* Allocates GFP_KERNEL, cannot be called under any spinlock: */
void sched_autogroup_create_attach(struct task_struct *p)
{
	struct autogroup *ag = autogroup_create();

	autogroup_move_group(p, ag);

	/* Drop extra reference added by autogroup_create(): */
	autogroup_kref_put(ag);
}
EXPORT_SYMBOL(sched_autogroup_create_attach);

/* Cannot be called under siglock. Currently has no users: */
void sched_autogroup_detach(struct task_struct *p)
{
	autogroup_move_group(p, &autogroup_default);
}
EXPORT_SYMBOL(sched_autogroup_detach);

void sched_autogroup_fork(struct signal_struct *sig)
{
	sig->autogroup = autogroup_task_get(current);
}

void sched_autogroup_exit(struct signal_struct *sig)
{
	autogroup_kref_put(sig->autogroup);
}

static int __init setup_autogroup(char *str)
{
	sysctl_sched_autogroup_enabled = 0;

	return 1;
}
__setup("noautogroup", setup_autogroup);

#ifdef CONFIG_PROC_FS

int proc_sched_autogroup_set_nice(struct task_struct *p, int nice)
{
	static unsigned long next = INITIAL_JIFFIES;
	struct autogroup *ag;
	unsigned long shares;
	int err, idx;

	if (nice < MIN_NICE || nice > MAX_NICE)
		return -EINVAL;

	err = security_task_setnice(current, nice);
	if (err)
		return err;

	if (nice < 0 && !can_nice(current, nice))
		return -EPERM;

	/* This is a heavy operation, taking global locks.. */
	if (!capable(CAP_SYS_ADMIN) && time_before(jiffies, next))
		return -EAGAIN;

	next = HZ / 10 + jiffies;
	ag = autogroup_task_get(p);

	idx = array_index_nospec(nice + 20, 40);
	shares = scale_load(sched_prio_to_weight[idx]);

	/* A governor switch rebuilds the group from ag->nice; keep it out */
	sched_gov_tg_read_lock();
	down_write(&ag->lock);
	err = sched_group_set_shares(ag->tg, shares);
	if (!err)
		ag->nice = nice;
	up_write(&ag->lock);
	sched_gov_tg_read_unlock();

	autogroup_kref_put(ag);

	return err;
}

void proc_sched_autogroup_show_task(struct task_struct *p, struct seq_file *m)
{
	struct autogroup *ag = autogroup_task_get(p);

	/* Not ag->tg, which a governor switch replaces and frees */
	if (ag == &autogroup_default)
		goto out;

	down_read(&ag->lock);
	seq_printf(m, "/autogroup-%ld nice %d\n", ag->id, ag->nice);
	up_read(&ag->lock);

out:
	autogroup_kref_put(ag);
}
#endif /* CONFIG_PROC_FS */

int autogroup_path(struct task_group *tg, char *buf, int buflen)
{
	if (!task_group_is_autogroup(tg))
		return 0;

	return snprintf(buf, buflen, "%s-%ld", "/autogroup", tg->autogroup->id);
}

#ifdef CONFIG_SCHED_GOVERNORS
/*
 * A governor switch rebuilds each live autogroup's task group for the new
 * governor, as a group's per-CPU state belongs to the governor that
 * allocated it (see sched_gov_tgs). It does so under sched_gov_mutex, with
 * sched_gov_tg_rwsem held for writing, so no autogroup is created, and no
 * autogroup's nice value changes, in the meantime:
 *
 * autogroup_switch_prepare()	before the CPUs are stopped: take a
 *				reference on each live autogroup, and build
 *				and online its new group, as autogroup_create()
 *				does, but not linked yet.
 * autogroup_switch_ready()	every CPU stopped: are the groups on the
 *				task_groups list the ones prepared?
 * autogroup_switch_graft()	every CPU stopped, the new governor active:
 *				link each new group in the old one's place.
 * autogroup_switch_task()	every CPU stopped, a task's rq locked: move
 *				the task to the new group of its autogroup.
 * autogroup_switch_finish()	after: tear the old groups down if the switch
 *				was made, as autogroup_destroy() does, or else
 *				the new ones, and drop the references. Each
 *				group is torn down by its own governor.
 *
 * A new group is onlined before the stop, by a governor not active yet, so
 * that the CPUs stay stopped no longer than needed: it is empty, and not
 * linked anywhere until the graft.
 *
 * The old groups' teardown is synchronous, so that the next switch cannot
 * find them half torn down.
 */
struct autogroup_switch {
	struct task_group	*old;
	struct task_group	*new;
	struct autogroup	*ag;
};

static struct autogroup_switch *autogroup_sw;
static int autogroup_sw_nr;

static int autogroup_switch_cmp(const void *a, const void *b)
{
	const struct autogroup_switch *x = a, *y = b;

	if (x->old == y->old)
		return 0;
	return x->old < y->old ? -1 : 1;
}

static struct autogroup_switch *autogroup_switch_find(struct task_group *tg)
{
	struct autogroup_switch key = { .old = tg };

	return bsearch(&key, autogroup_sw, autogroup_sw_nr, sizeof(key),
		       autogroup_switch_cmp);
}

int autogroup_switch_prepare(const struct sched_governor *gov)
{
	struct task_group *tg;
	int nr = 0;

	lockdep_assert_held_write(&sched_gov_tg_rwsem);

	scoped_guard (rcu) {
		list_for_each_entry_rcu(tg, &task_groups, list)
			nr += task_group_is_autogroup(tg);
	}
	if (!nr)
		return 0;

	autogroup_sw = kcalloc(nr, sizeof(*autogroup_sw), GFP_KERNEL);
	if (!autogroup_sw)
		return -ENOMEM;

	/* None can be created now, but some may have started dying */
	scoped_guard (rcu) {
		list_for_each_entry_rcu(tg, &task_groups, list) {
			if (autogroup_sw_nr == nr)
				break;
			if (!task_group_is_autogroup(tg) ||
			    !kref_get_unless_zero(&tg->autogroup->kref))
				continue;
			autogroup_sw[autogroup_sw_nr].old = tg;
			autogroup_sw[autogroup_sw_nr].ag = tg->autogroup;
			autogroup_sw_nr++;
		}
	}

	for (int i = 0; i < autogroup_sw_nr; i++) {
		struct autogroup_switch *sw = &autogroup_sw[i];
		/* Set with sched_gov_tg_rwsem held for reading */
		int nice = sw->ag->nice;

		sw->new = sched_gov_create_group(gov);
		if (!sw->new) {
			autogroup_switch_finish(false);
			return -ENOMEM;
		}
		/* Not on any list yet, but the ops may look at its parent */
		sw->new->parent = &root_task_group;
		INIT_LIST_HEAD(&sw->new->children);
		autogroup_rt_redirect(sw->new);
		sw->new->autogroup = sw->ag;
		/* As proc_sched_autogroup_set_nice() did for the old group */
		if (nice) {
			unsigned long shares = scale_load(sched_prio_to_weight[nice + 20]);

			guard(mutex)(&cpu_weight_mutex);
			WARN_ON_ONCE(gov->ops.set_shares(sw->new, shares));
		}
		gov->ops.online_tg(sw->new);
	}

	sort(autogroup_sw, autogroup_sw_nr, sizeof(*autogroup_sw),
	     autogroup_switch_cmp, NULL);
	return 0;
}

/*
 * Every group but the root on the list is a live autogroup: the caller has
 * checked that sched_gov_tgs is zero.
 */
bool autogroup_switch_ready(void)
{
	struct task_group *tg;
	int nr = 0;

	/* A group halfway off the lists, see autogroup_switch_graft() */
	if (sched_gov_tgs_unlinking_now())
		return false;

	list_for_each_entry(tg, &task_groups, list) {
		if (tg == &root_task_group)
			continue;
		if (!autogroup_switch_find(tg))
			return false;
		nr++;
	}
	return nr == autogroup_sw_nr;
}

/*
 * The lists are edited without task_group_lock, which is a sleeping lock
 * on PREEMPT_RT, so its holder may be stopped halfway. Its holders are
 * sched_online_group(), for groups being created, which are counted in
 * sched_gov_tgs or, for autogroups, kept out by sched_gov_tg_rwsem, and
 * sched_release_group(), counted in sched_gov_tgs_unlinking; the caller
 * and autogroup_switch_ready() have checked both counts are zero. RCU
 * readers walking the lists go on from an old group as from a group just
 * released.
 */
void autogroup_switch_graft(void)
{
	for (int i = 0; i < autogroup_sw_nr; i++) {
		struct autogroup_switch *sw = &autogroup_sw[i];

		list_replace_rcu(&sw->old->list, &sw->new->list);
		list_replace_rcu(&sw->old->siblings, &sw->new->siblings);
		WRITE_ONCE(sw->ag->tg, sw->new);
	}
}

void autogroup_switch_task(struct task_struct *p)
{
	struct autogroup_switch *sw;

	if (!autogroup_sw_nr || !task_group_is_autogroup(p->sched_task_group))
		return;

	sw = autogroup_switch_find(p->sched_task_group);
	if (sw)
		p->sched_task_group = sw->new;
}

void autogroup_switch_finish(bool switched)
{
	int i;

	if (switched) {
		/* As sched_destroy_group(), and see sched_unregister_group() */
		synchronize_rcu();
		for (i = 0; i < autogroup_sw_nr; i++) {
			autogroup_rt_unlink(autogroup_sw[i].old);
			sched_gov_unregister_tg(autogroup_sw[i].old);
		}
		synchronize_rcu();
		for (i = 0; i < autogroup_sw_nr; i++)
			sched_gov_free_group(autogroup_sw[i].old);
	} else {
		/* Never linked, so nothing can be looking at them */
		for (i = 0; i < autogroup_sw_nr && autogroup_sw[i].new; i++) {
			autogroup_rt_unlink(autogroup_sw[i].new);
			sched_gov_unregister_tg(autogroup_sw[i].new);
			sched_gov_free_group(autogroup_sw[i].new);
		}
	}

	for (i = 0; i < autogroup_sw_nr; i++)
		autogroup_kref_put(autogroup_sw[i].ag);

	kfree(autogroup_sw);
	autogroup_sw = NULL;
	autogroup_sw_nr = 0;
}
#endif /* CONFIG_SCHED_GOVERNORS */
