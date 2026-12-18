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
	DEFINE_STATIC_CALL(sched_gov_##op, sched_gov_default_##op);	\
	static_assert(__same_type(&sched_gov_default_##op, ret (*)params));
#include "gov_ops.h"
