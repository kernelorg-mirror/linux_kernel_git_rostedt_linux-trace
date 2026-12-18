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

/* The governors built in */
static const struct sched_governor *const sched_governors[] = {
	&sched_gov_server_governor,
};

/* The active governor */
static const struct sched_governor *sched_gov_cur = &sched_gov_default(governor);

/*
 * /sys/kernel/debug/sched/governors lists the governors built in, the
 * active one in brackets.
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

static int sched_gov_open(struct inode *inode, struct file *filp)
{
	return single_open(filp, sched_gov_show, NULL);
}

static const struct file_operations sched_gov_fops = {
	.open		= sched_gov_open,
	.read		= seq_read,
	.llseek		= seq_lseek,
	.release	= single_release,
};

void __init sched_gov_debugfs_init(struct dentry *parent)
{
	debugfs_create_file("governors", 0444, parent, NULL, &sched_gov_fops);
}
