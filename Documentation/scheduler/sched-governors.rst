.. SPDX-License-Identifier: GPL-2.0

===================
Scheduler governors
===================

The scheduling class that runs ``SCHED_NORMAL``, ``SCHED_BATCH`` and
``SCHED_IDLE`` tasks is called the *governor*. The real-time, deadline,
stop and idle classes are not governors, and are the same whatever the
governor is.

With ``CONFIG_SCHED_GOVERNORS=n`` (the default) the kernel has exactly one
governor, chosen at build time, and the scheduler calls it directly. With
``CONFIG_SCHED_GOVERNORS=y`` the scheduler calls the governor through
static calls, and the governor can be changed at run time.

The governors are:

``server``
  EEVDF, the fair class (see Documentation/scheduler/sched-eevdf.rst).
  It is the default.

``desktop``
  The Multiple Queue Skiplist Scheduler (MuQSS) by Con Kolivas, built in
  with ``CONFIG_SCHED_GOV_DESKTOP``. See `The desktop governor`_.


The desktop governor
====================

Each CPU queues its runnable tasks in a skip list ordered by virtual
deadline, and runs the earliest. Every task gets the same time slice,
2ms by default, or the slice it asked for with ``sched_setattr()``; when
it runs out, the task gets a new one and a deadline that far ahead of the
current time, scaled by its nice value, 10% more per nice level. The
deadlines share out the CPU: nice 19 gets about 3% of what nice 0 gets.
A task that has slept long has an early deadline, and so a short
wakeup latency. ``SCHED_IDLE`` tasks run after all others;
``SCHED_BATCH`` tasks get a new, later deadline every time they stop
running.

The time slice, ``rr_interval``, is set in ms (1 to 1000) with
``rr_interval=`` at boot, or at run time through
``/sys/kernel/debug/sched/desktop_rr_interval``; a task gets the new
value with its next slice. A shorter interval gives lower latency between
tasks of the same nice value, a longer one less switching. Without the
hrtick, only the tick ends a slice; with ``HZ`` below 500, set the
interval to a tick or more, or nice levels get closer to equal shares.

There is no load balancer. When a CPU picks a task, it takes the
earliest deadline from any CPU's queue it can lock without waiting, if
that is earlier than its own; and on each tick, a CPU with tasks waiting
moves one of them to an idle CPU it may run on. A woken task goes to an
idle CPU if it can, the closest to where it last ran; else to the
closest CPU it can preempt; else to the least loaded one. With core
scheduling enabled, a CPU takes no tasks from others when it picks, so
tasks move only when they wake up, or on the tick to an idle CPU whose
core runs tasks of the same cookie.

As in MuQSS, the CPUs of a group can share one queue, and with it one
runqueue lock: by default, the CPUs sharing a cache (``mc``, those of
the MC scheduling domain). A CPU then runs the earliest deadline of its
group every time it picks, taking the task from the CPU it was queued
for under the lock it already holds, and looks at the other groups'
queues as above. A task that may not run on every CPU of its group
waits in a queue of the CPU's own, so the others need not pick past it;
the tick moves it to an idle CPU it may run on, as above. A task that
waits on the shared queue while an idle CPU of its group could run it
wakes that CPU.
The groups are set at boot with ``rqshare=``, and at run time through
``/sys/kernel/debug/sched/desktop_rqshare``: ``none``, ``smt`` (the
threads of a core), ``mc``, ``node`` or ``all``. While the desktop
governor is active, a write regroups the CPUs at once, with every CPU
stopped briefly and the queued tasks moved to the new groups' queues;
while another governor is active, it sets the grouping of the next
switch to the desktop governor. As the shared lock is the runqueue lock,
it also serializes the real-time and deadline scheduling of the whole
group, and the interrupts that wake its tasks; ``none`` keeps every CPU
apart.

Core scheduling and shared queues exclude each other: a CPU could take
only its own core's tasks from a shared queue, and would have to pick
past the others'. A switch to the desktop governor while core scheduling
is in use (a task has a cookie, see :doc:`core-scheduling
<../admin-guide/hw-vuln/core-scheduling>`) shares no queues, and says so
in the kernel log. While the desktop governor is active with a level
other than ``none``, even if no group has two CPUs online, the first
``PR_SCHED_CORE_CREATE`` fails with ``EBUSY``. To use core scheduling
with the desktop governor, make the cookies while the server governor is
active and then switch, or write ``none`` to ``desktop_rqshare`` (or boot
with ``rqshare=none``). While the desktop governor is active, writing a
level that shares queues while core scheduling is in use fails with
``EBUSY``; while another governor is active, the write succeeds, and the
next switch to desktop shares nothing, as above.

Unlike MuQSS, it schedules only ``SCHED_NORMAL``, ``SCHED_BATCH`` and
``SCHED_IDLE`` tasks: real-time and deadline tasks stay in their own
classes, and ``SCHED_ISO`` does not exist.

As with MuQSS's high-resolution expiry, a time slice ends on time, with
the scheduler's high-resolution timer tick (the ``HRTICK_DESKTOP``
feature in ``/sys/kernel/debug/sched/features``, on by default). Without
high-resolution timers, or with the feature off, slices end on the
tick: up to a tick late, or half a tick early. The hrtick costs a timer
reprogram on each switch to a desktop task; the server governor's own
hrtick (``HRTICK``) is on by default only where the architecture defers
that reprogram (``CONFIG_HRTIMER_REARM_DEFERRED``).

As with the server governor, the fair server runs desktop tasks on a
CPU that real-time tasks keep busy, 50ms of every second by default
(see ``/sys/kernel/debug/sched/fair_server/``). There is one fair server
per CPU, whichever governor is active.

It has no group scheduling: the tasks of all task groups are scheduled
as one, and a group's ``cpu.weight``, ``cpu.idle`` and ``cpu.max`` have
no effect. They read and take writes as under the server governor, and
the values written are kept, but not used. A cgroup with the ``cpu``
controller can be made while it is active, but then gets in the way of
a switch to another governor, as any does (see `When a switch fails`_).
Autogroups have no effect either, but are rebuilt by a switch back.

The CPU frequency is chosen from the time each CPU spent running
desktop tasks, tracked per CPU as it is for real-time tasks.

NUMA balancing scans tasks' memory from desktop's tick, as from the
server governor's, and migrates memory to the node the task runs on.
Tasks are not moved toward the node holding their memory: that needs
the server governor's load balancer. On a machine with several NUMA
nodes, the scan's hinting faults and migrations can cost a game with a
large working set as much as half of its 1% low frame rate, under
either governor; ``numa_balancing=disable`` on the kernel command line,
or ``kernel.numa_balancing=0``, turns it off. On a machine with one
node it does not run.

``/proc/<pid>/sched`` shows, instead of the server governor's fields,
each task's virtual deadline (``dt.deadline``), how far ahead it was set
(``dt.deadline_diff``) and what is left of its time slice
(``dt.time_slice``), all in ms, and the state of NUMA balancing.


Configuration
=============

``CONFIG_SCHED_GOVERNORS``
  Build the governors in, and allow switching between them. On
  architectures with ``HAVE_STATIC_CALL_INLINE`` each governor call is
  patched into a direct call. With ``HAVE_STATIC_CALL`` alone it goes
  through a trampoline. Elsewhere it is an indirect call, so this option
  costs performance there.

``Default SCHED_OTHER governor`` (``CONFIG_SCHED_GOV_DEFAULT_*``)
  The governor the kernel boots with. Without ``CONFIG_SCHED_GOVERNORS``
  it is the only one built in.


Selecting a governor
====================

``/sys/kernel/debug/sched/governors`` lists the governors built in, with
the active one in brackets::

  # cat /sys/kernel/debug/sched/governors
  [server]

Writing a governor's name to it switches to that governor. The write
returns once the switch is done, or fails::

  # echo server > /sys/kernel/debug/sched/governors

The file is in debugfs, so it is not a stable ABI.

The ``sched_governor=`` boot parameter switches to the named governor
during boot, at ``core_initcall()`` time. Without it, the default chosen
in Kconfig ("Default SCHED_OTHER governor") is switched to the same way:
the kernel always starts on server, which cannot fail. An unknown name
selects the Kconfig default, and a switch that fails keeps server, each
with a warning in the kernel log.

Switching to the active governor is allowed. It does everything a switch
to another governor does.


What a switch does
==================

A switch resets the governor state of every task but the idle tasks, as
if the task had just been forked, whatever the task's class. It does not
lose what the user set: nice value, policy, the slice requested with
``sched_setattr()``, utilization clamps, affinity and task group stay as
they were, and the new governor applies them again. Tasks of other
classes get the new governor's state for when they come back to it, for
example when a real-time task is deboosted.

Load tracking starts again, as for new tasks. Tasks that are runnable at
the time of the switch get the estimate of a new task, and sleeping tasks
start from zero. Load balancing and frequency selection may be a little
off for a short while after a switch.

The governors' per-CPU state (each runqueue's part for the governor) is
not reset. A governor's per-CPU state is only used while it is active, so
a governor switched back to finds it as it last left it.

Accounting outside the scheduler, such as CPU time, is not affected.

``/proc/<pid>/sched`` shows the fields every governor keeps up for every
task, such as its run time, migrations, switches and wait and sleep
statistics, and only the fields the active governor keeps up: under the
server governor, a task's vruntime, load weight and load averages, the
statistics of fair's load balancing and wakeup placement, and the state
of NUMA balancing; under another governor, that governor's own, and
under the desktop governor the state of NUMA balancing too. Tools
that read the file see different fields under each governor.


When a switch fails
===================

``EINVAL``
  No governor of that name is built in.

``EBUSY``
  A cgroup with the ``cpu`` controller enabled, other than the root,
  exists (with ``CONFIG_FAIR_GROUP_SCHED``). Such a task group holds
  per-CPU state that belongs to the governor that allocated it, and that
  state cannot be carried over. Remove the cgroups, or disable the ``cpu``
  controller in their parents' ``cgroup.subtree_control``, and try again.
  A removed cgroup stops getting in the way once it is released, when no
  task refers to it any more; a task that has exited but not been reaped
  still does.

  ``EBUSY`` is also returned if forks already in progress do not finish,
  kernel threads keep forking, or autogroups keep changing, for the whole
  time the switch keeps retrying (100 tries, 10ms apart). See below.

``ENOMEM``
  New task groups for the autogroups could not be allocated.

On failure the active governor stays as it was.


Autogroups
----------

Autogroups (``CONFIG_SCHED_AUTOGROUP``, see ``sched_autogroup_enabled`` in
Documentation/admin-guide/sysctl/kernel.rst) do not block a switch. The
switch builds a new task group for each one under the new governor, with
the same nice value, moves the autogroup's tasks into it, and tears the
old group down. ``/proc/<pid>/autogroup`` is the same before and after.


How a switch works
==================

Switches are serialized with one another, and with enabling and disabling
a sched_ext scheduler, which also moves every task between classes. While
a switch runs, no autogroup is created and no autogroup's nice value
changes; those wait for the switch to finish.

The switch runs in ``stop_machine()``: every CPU stops in a high-priority
stopper thread, so no other task runs and no CPU is in the middle of a
scheduler operation. With the CPUs stopped the switch checks the reasons
to fail, makes the new governor active, and then walks every task and
resets it under its runqueue lock.

A fork between ``sched_fork()`` and the point where the new task is added
to the scheduler's task list would be missed by that walk. Forks in that
window are counted, and a switch that finds one backs out, sleeps 10ms and
tries again, up to 100 times. So that the count drops to zero even while
tasks keep forking, new forks wait at the start of ``sched_fork()`` while a
switch is trying, each for that one switch; kernel threads' forks do not
wait. A task killed while it waits fails its fork with ``EINTR``. When no
switch is going on, this costs a fork a single patched-out jump (a static
key; a test of it without ``CONFIG_JUMP_LABEL``).

Before and after ``stop_machine()`` the scheduler's calls into the
governor are repointed. During the switch they go through forwarders that
call the active governor, so every call goes to the same governor while
the static calls change.


Cost and latency
================

A switch stops every CPU for the time it takes to walk every task in the
system. Nothing else runs meanwhile, real-time tasks included, on
``PREEMPT_RT`` too. A switch is meant to be done at boot, with
``sched_governor=`` or early in user space, when there are few tasks, not
on a system running latency-sensitive work.

While a switch is trying, new forks wait for it (see above): no task in
user space, real-time tasks included, can fork for as long as the switch
takes, which is up to about a second when forks already in progress keep
it retrying. A real-time task that forks then waits on the task doing the
switch, whatever that task's priority. CPU hotplug waits for the switch
too, for as long, and while a hotplug waits, so does anything else that
takes the CPU hotplug lock, such as a static key change or a move of a
task to another cgroup.

Most of the time a switch takes, but not the time the CPUs are stopped,
goes to updating the static calls, and, with autogroups, to building the
new task groups and to two RCU grace periods before the old ones are
freed. In a 4 CPU virtual machine with about 100 tasks a switch takes
around 40ms in all, and around 60ms with a few autogroups.


Dead tasks
==========

A task that has exited and switched out for the last time is no longer on
the scheduler's task list, so a switch made after that does not reset it.
Until its parent reaps it, its policy, nice value, slice or affinity can
still be set. For such a task the scheduler stores what is set, but calls
neither the governor nor a governor's class, as its state may belong to a
governor no longer active. ``sched_getattr()`` reports the stored values,
so the slice is the one the task asked for, or 0, and the governor's
columns are left out of its line in the debug output. The classes that are
not governors are called as before. Until there has been a switch, such a
task is handled as without ``CONFIG_SCHED_GOVERNORS``.


Writing a governor
==================

A governor is described by ``struct sched_governor`` in
``kernel/sched/sched.h``:

``name``
  The name written to ``/sys/kernel/debug/sched/governors``.

``class``
  The governor's scheduling class. ``sched_gov_class()`` returns the
  active governor's class, so the class order and the class picked for a
  ``SCHED_NORMAL``, ``SCHED_BATCH`` or ``SCHED_IDLE`` task follow the
  switch.

``ops``
  The governor's function for each op. The ops are listed once, in
  ``kernel/sched/gov_ops.h``. That list generates the static calls, the
  type checks, ``struct sched_gov_ops`` and the switch's forwarders. Every
  op must be set, as the forwarders do not check.

``init_task_switch``
  The last step of resetting a task for a switch to this governor, after
  ``init_task``, ``init_task_fork`` and ``set_task_rq()``, with the task's
  runqueue locked. It is called for every task but new tasks not woken
  yet, and must leave the task as ``switched_to()`` expects a task coming
  from another class.

The rules the ops follow:

- Ops are called with preemption disabled (``sched_gov_call()`` checks it
  under lockdep), so that ``stop_machine()`` finds no CPU inside one.
- The fork-time ops (``init_task``, ``init_task_fork``) are called
  preemptible on a new task. The count of forks in progress keeps the
  switch out of them.
- The debug output ops may be called from any context.
- The task group ops are called preemptible. A switch is kept out of them
  by the count of live task groups, and, for autogroups, by
  ``sched_gov_tg_rwsem``. A group records the governor that allocated it,
  and is torn down with that governor's ops, whichever governor is active
  by then.
- ``online_tg`` may be called before the governor is active: a switch
  onlines the autogroups' new groups for the governor it switches to
  before stopping the CPUs. The groups are empty and not linked yet.
- ``unregister_tg`` must stop whatever the governor does with a group on
  its own, such as timers and load tracking. Until it is called, that
  work may go on after a switch to another governor.
- A task that exited before the last switch gets no op and no call into a
  governor's class (see `Dead tasks`_).
