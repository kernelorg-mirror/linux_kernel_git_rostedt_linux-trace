/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The governor ops, one SCHED_GOV_OP(op, ret, params, args) per op: its
 * name, its return type, its parameter list and the argument list that
 * passes those parameters on. Define SCHED_GOV_OP() before including this
 * file; it is included once for each thing generated from the list, so it
 * has no include guard and undefines SCHED_GOV_OP() at the end.
 *
 * An op exists under the same configuration as its DECLARE_SCHED_GOV_OP()
 * in sched.h. The list is what defines each op's static call (governor.c),
 * so an op declared but not listed fails to link, and an op listed but not
 * declared fails to build.
 */

SCHED_GOV_OP(pick_task, struct task_struct *,
	     (struct rq *rq, struct rq_flags *rf), (rq, rf))
SCHED_GOV_OP(balance_trigger, void, (struct rq *rq), (rq))
SCHED_GOV_OP(update_idle_core, void, (struct rq *rq), (rq))
SCHED_GOV_OP(update_idle, void, (struct rq *rq, bool idle), (rq, idle))
SCHED_GOV_OP(cpu_util, unsigned long, (int cpu), (cpu))
SCHED_GOV_OP(cpu_util_boost, unsigned long, (int cpu), (cpu))

SCHED_GOV_OP(init_task, void, (struct task_struct *p), (p))
SCHED_GOV_OP(init_task_fork, void, (struct task_struct *p), (p))
SCHED_GOV_OP(init_task_new, void, (struct task_struct *p), (p))
SCHED_GOV_OP(setparam, void,
	     (struct task_struct *p, const struct sched_attr *attr), (p, attr))
SCHED_GOV_OP(task_slice, u64, (struct task_struct *p), (p))
SCHED_GOV_OP(yield_skip, bool, (struct task_struct *p), (p))

SCHED_GOV_OP(print_sysctl, void, (struct seq_file *m), (m))
SCHED_GOV_OP(print_cpu, void, (struct seq_file *m, int cpu), (m, cpu))
SCHED_GOV_OP(print_task_header, void, (struct seq_file *m), (m))
SCHED_GOV_OP(print_task, void,
	     (struct seq_file *m, struct task_struct *p), (m, p))
SCHED_GOV_OP(print_task_sched, void,
	     (struct seq_file *m, struct task_struct *p,
	      enum sched_gov_task_part part), (m, p, part))

#ifdef CONFIG_NO_HZ_COMMON
SCHED_GOV_OP(nohz_balance_enter_idle, void, (int cpu), (cpu))
SCHED_GOV_OP(nohz_run_idle_balance, void, (int cpu), (cpu))
SCHED_GOV_OP(nohz_balance_exit_idle, void, (struct rq *rq), (rq))
#endif

#if defined(CONFIG_NO_HZ_FULL) && defined(CONFIG_CGROUP_SCHED)
SCHED_GOV_OP(task_bw_constrained, bool, (struct task_struct *p), (p))
#endif

#ifdef CONFIG_SCHED_CORE
SCHED_GOV_OP(core_prio_less, bool,
	     (const struct task_struct *a, const struct task_struct *b, bool fi),
	     (a, b, fi))
SCHED_GOV_OP(core_task_picked, void,
	     (struct rq *rq, struct task_struct *p, bool in_fi), (rq, p, in_fi))
#endif

#ifdef CONFIG_FAIR_GROUP_SCHED
SCHED_GOV_OP(set_task_rq, void, (struct task_struct *p, unsigned int cpu),
	     (p, cpu))
SCHED_GOV_OP(alloc_tg, int, (struct task_group *tg, struct task_group *parent),
	     (tg, parent))
SCHED_GOV_OP(online_tg, void, (struct task_group *tg), (tg))
SCHED_GOV_OP(unregister_tg, void, (struct task_group *tg), (tg))
SCHED_GOV_OP(free_tg, void, (struct task_group *tg), (tg))
SCHED_GOV_OP(set_shares, int, (struct task_group *tg, unsigned long shares),
	     (tg, shares))
SCHED_GOV_OP(set_idle, int, (struct task_group *tg, long idle), (tg, idle))
#endif

#ifdef CONFIG_CFS_BANDWIDTH
SCHED_GOV_OP(set_bandwidth, void,
	     (struct task_group *tg, u64 period, u64 quota, u64 burst),
	     (tg, period, quota, burst))
#endif

#undef SCHED_GOV_OP
