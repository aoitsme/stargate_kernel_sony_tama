/*
 * CPUFreq governor based on scheduler-provided CPU utilization data.
 *
 * Copyright (C) 2016, Intel Corporation
 * Author: Rafael J. Wysocki <rafael.j.wysocki@intel.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/cpufreq.h>
#include <linux/hrtimer.h>
#include <linux/kthread.h>
#include <linux/slab.h>
#include <trace/events/power.h>
#include <linux/sched/sysctl.h>
#include "sched.h"
#include "tune.h"

struct sugov_tunables {
	struct gov_attr_set attr_set;
	unsigned int up_rate_limit_us;
	unsigned int down_rate_limit_us;
	bool iowait_boost_enable;
	bool up_rate_retry;
};

struct sugov_policy {
	struct cpufreq_policy *policy;

	struct sugov_tunables *tunables;
	struct list_head tunables_hook;

	raw_spinlock_t update_lock;
	u64 last_freq_update_time;
	s64 min_rate_limit_ns;
	s64 up_rate_delay_ns;
	s64 down_rate_delay_ns;
	unsigned int next_freq;
	unsigned int cached_raw_freq;
#ifdef HAVE_SUGOV_UP_RATE_RETRY
	struct hrtimer retry_timer;
	cpumask_t retry_cpus;
#endif

	/* The next fields are only needed if fast switch cannot be used. */
	struct irq_work irq_work;
	struct kthread_work work;
	struct mutex work_lock;
	struct kthread_worker worker;
	struct task_struct *thread;
	bool work_in_progress;

	bool limits_changed;
	bool need_freq_update;
	bool shared;
};

struct sugov_cpu {
	struct update_util_data update_util;
	struct sugov_policy *sg_policy;

	bool iowait_boost_pending;
	unsigned int iowait_boost;
	unsigned int iowait_boost_max;
	u64 last_update;

	unsigned long bw_min;
	unsigned long max;
	unsigned int cpu;

	/* The field below is for single-CPU policies only. */
#ifdef CONFIG_NO_HZ_COMMON
	unsigned long saved_idle_calls;
#endif
};

static DEFINE_PER_CPU(struct sugov_cpu, sugov_cpu);
static DEFINE_PER_CPU(struct sugov_tunables *, cached_tunables);

/************************ Governor internals ***********************/

static bool sugov_should_update_freq(struct sugov_policy *sg_policy, u64 time)
{
	s64 delta_ns;

	/* Only the fast path has to change frequency on the calling CPU. */
	if (sg_policy->policy->fast_switch_enabled &&
	    !cpufreq_can_do_remote_dvfs(sg_policy->policy))
		return false;

	if (unlikely(READ_ONCE(sg_policy->limits_changed))) {
		WRITE_ONCE(sg_policy->limits_changed, false);
		sg_policy->need_freq_update = true;

		/*
		 * Clear the flag before reading the policy limits in
		 * cpufreq_driver_resolve_freq(). Pairs with sugov_limits().
		 */
		smp_mb();
	}
	if (sg_policy->need_freq_update)
		return true;

	/* No need to recalculate next freq for min_rate_limit_us
	 * at least. However we might still decide to further rate
	 * limit once frequency change direction is decided, according
	 * to the separate rate limits.
	 */

	delta_ns = time - sg_policy->last_freq_update_time;
	return delta_ns >= sg_policy->min_rate_limit_ns;
}

static bool sugov_up_down_rate_limit(struct sugov_policy *sg_policy, u64 time,
				     unsigned int next_freq)
{
	s64 delta_ns;

	delta_ns = time - sg_policy->last_freq_update_time;

	if (next_freq > sg_policy->next_freq &&
	    delta_ns < sg_policy->up_rate_delay_ns)
			return true;

	if (next_freq < sg_policy->next_freq &&
	    delta_ns < sg_policy->down_rate_delay_ns)
			return true;

	return false;
}

static void sugov_cancel_retry(struct sugov_policy *sg_policy)
{
#ifdef HAVE_SUGOV_UP_RATE_RETRY
	if (!cpumask_empty(&sg_policy->retry_cpus)) {
		cpumask_clear(&sg_policy->retry_cpus);
		/* Never wait here: the callback also takes update_lock. */
		if (hrtimer_is_queued(&sg_policy->retry_timer))
			hrtimer_try_to_cancel(&sg_policy->retry_timer);
	}
#endif
}

static void sugov_update_commit(struct sugov_policy *sg_policy, u64 time,
				unsigned int next_freq)
{
	struct cpufreq_policy *policy = sg_policy->policy;
	bool forced = sg_policy->need_freq_update;
	unsigned int actual_freq = 0;

	sg_policy->need_freq_update = false;
	if (sg_policy->next_freq == next_freq)
		return;

	/* Policy limits and DL bandwidth increases bypass both delays. */
	if (!forced && sugov_up_down_rate_limit(sg_policy, time, next_freq)) {
		/* Zero is a valid request when UCLAMP_MAX is zero. */
		sg_policy->cached_raw_freq = UINT_MAX;
		return;
	}

	if (policy->fast_switch_enabled) {
		actual_freq = cpufreq_driver_fast_switch(policy, next_freq);
		if (!actual_freq) {
			/* The same target must remain eligible for a retry. */
			sg_policy->cached_raw_freq = UINT_MAX;
			sg_policy->need_freq_update = forced;
			return;
		}
	}

	WRITE_ONCE(sg_policy->next_freq, next_freq);
	WRITE_ONCE(sg_policy->last_freq_update_time, time);
	sugov_cancel_retry(sg_policy);

	if (actual_freq) {
		policy->cur = actual_freq;
		trace_cpu_frequency(actual_freq, smp_processor_id());
	} else if (!sg_policy->work_in_progress) {
		sg_policy->work_in_progress = true;
		sched_irq_work_queue(&sg_policy->irq_work);
	}
}

static unsigned int sugov_raw_freq(struct cpufreq_policy *policy,
				   unsigned long util, unsigned long max)
{
	unsigned int freq = policy->cpuinfo.max_freq;

	/* Non-invariant utilization must be able to request a higher OPP. */
	if (!arch_scale_freq_invariant())
		freq = map_util_perf(policy->cur);
	return map_util_freq(util, freq, max);
}

/* Resolve the request to a driver-supported frequency within policy limits. */
static unsigned int get_next_freq(struct sugov_policy *sg_policy,
				  unsigned long util, unsigned long max)
{
	struct cpufreq_policy *policy = sg_policy->policy;
	unsigned int freq = sugov_raw_freq(policy, util, max);

	trace_sugov_next_freq(policy->cpu, util, max, freq);

	if (freq == sg_policy->cached_raw_freq && !sg_policy->need_freq_update)
		return sg_policy->next_freq;

	sg_policy->cached_raw_freq = freq;
	return cpufreq_driver_resolve_freq(policy, freq);
}

/* Restart from the minimum OPP after a tick without CPU updates. */
static bool sugov_iowait_reset(struct sugov_cpu *sg_cpu, u64 time, bool boost)
{
	s64 delta_ns = time - sg_cpu->last_update;

	if (delta_ns <= TICK_NSEC &&
	    READ_ONCE(sg_cpu->sg_policy->tunables->iowait_boost_enable))
		return false;

	sg_cpu->iowait_boost = boost ? sg_cpu->sg_policy->policy->min : 0;
	sg_cpu->iowait_boost_pending = boost;
	return true;
}

/* Double the boost at most once between two utilization samples. */
static void sugov_iowait_boost(struct sugov_cpu *sg_cpu, u64 time,
			       unsigned int flags)
{
	struct sugov_policy *sg_policy = sg_cpu->sg_policy;
	bool boost = (flags & SCHED_CPUFREQ_IOWAIT) &&
		     READ_ONCE(sg_policy->tunables->iowait_boost_enable);

	if (sg_cpu->iowait_boost && sugov_iowait_reset(sg_cpu, time, boost))
		return;
	if (!boost || sg_cpu->iowait_boost_pending)
		return;

	sg_cpu->iowait_boost_pending = true;
	if (sg_cpu->iowait_boost)
		sg_cpu->iowait_boost = min(sg_cpu->iowait_boost << 1,
					   sg_cpu->iowait_boost_max);
	else
		sg_cpu->iowait_boost = sg_policy->policy->min;
}

/* Consume a pending boost or halve it if no new I/O wakeup arrived. */
static unsigned long sugov_iowait_apply(struct sugov_cpu *sg_cpu, u64 time,
				       unsigned long capacity)
{
	struct sugov_policy *sg_policy = sg_cpu->sg_policy;

	if (!sg_cpu->iowait_boost)
		return 0;

	/* A sibling can sample this CPU without an update on it. */
	if (sugov_iowait_reset(sg_cpu, time, false))
		return 0;

	if (sg_cpu->iowait_boost_pending) {
		sg_cpu->iowait_boost_pending = false;
	} else {
		sg_cpu->iowait_boost >>= 1;
		if (sg_cpu->iowait_boost < sg_policy->policy->min) {
			sg_cpu->iowait_boost = 0;
			return 0;
		}
	}

	/* Convert from kHz using this CPU's own capacity. */
	return div_u64((u64)sg_cpu->iowait_boost * capacity,
		       sg_cpu->iowait_boost_max);
}

static unsigned long sugov_cpu_perf(struct rq *rq, unsigned long capacity,
				    unsigned long boost, unsigned long *bw_min,
				    u64 idle_ns)
{
	struct cpu_perf_limits limits = uclamp_rq_limits(rq, NULL);
	unsigned long util = cpu_util_cfs_boost(rq);

	util = effective_cpu_util(rq, util, capacity, &limits, idle_ns);
	if (bw_min)
		*bw_min = limits.min;

	return sugov_effective_cpu_perf(max(util, boost), limits);
}

static unsigned long sugov_get_util(struct sugov_cpu *sg_cpu, u64 time)
{
	struct rq *rq = cpu_rq(sg_cpu->cpu);
	unsigned long boost;
	s64 elapsed = time - sg_cpu->last_update;
	u64 idle_ns = 0;

	/*
	 * The NOHZ balancer may skip a sibling while its tick is stopped.
	 * Only age the time since both its last idle clock sample and its
	 * last governor update. WALT callbacks use a different clock.
	 */
	if (IS_ENABLED(CONFIG_NO_HZ_COMMON) && !IS_ENABLED(CONFIG_SCHED_WALT) &&
	    elapsed > 0 && idle_cpu(sg_cpu->cpu)) {
		s64 idle = time - u64_u32_load(rq->clock_idle);

		if (idle > 0)
			idle_ns = min(idle, elapsed);
	}

	sg_cpu->max = arch_scale_cpu_capacity(NULL, sg_cpu->cpu);
	boost = sugov_iowait_apply(sg_cpu, time, sg_cpu->max);
	return sugov_cpu_perf(rq, sg_cpu->max, boost, &sg_cpu->bw_min, idle_ns);
}

#ifdef HAVE_SUGOV_UP_RATE_RETRY
/*
 * Called under rq->lock after the normal utilization updates. Only inspect
 * the waking CPU: a hint must not consume an I/O boost, change the DL floor
 * or repeat a full policy scan on every wakeup.
 */
void sugov_wakeup(struct rq *rq)
{
	unsigned int cpu = cpu_of(rq);
	struct sugov_cpu *sg_cpu = &per_cpu(sugov_cpu, cpu);
	struct sugov_policy *sg_policy;
	struct cpufreq_policy *policy;
	unsigned long util, capacity;
	s64 elapsed, delay;
	u64 time = rq_clock(rq);

	/* Pair with the hook's RCU publication before reading sg_policy. */
	if (smp_load_acquire(&per_cpu(cpufreq_update_util_data, cpu)) !=
	    &sg_cpu->update_util)
		return;

	sg_policy = sg_cpu->sg_policy;
	policy = sg_policy->policy;

	/* Avoid a second policy lock on the common unrestricted wakeup. */
	elapsed = time - READ_ONCE(sg_policy->last_freq_update_time);
	if (!READ_ONCE(sg_policy->tunables->up_rate_retry) ||
	    READ_ONCE(sg_policy->next_freq) >= READ_ONCE(policy->max) ||
	    elapsed >= READ_ONCE(sg_policy->up_rate_delay_ns) ||
	    (policy->fast_switch_enabled &&
	     !cpufreq_can_do_remote_dvfs(policy)))
		return;

	raw_spin_lock(&sg_policy->update_lock);
	elapsed = time - sg_policy->last_freq_update_time;
	delay = sg_policy->up_rate_delay_ns - elapsed;
	if (elapsed < 0 || delay <= 0 ||
	    !READ_ONCE(sg_policy->tunables->up_rate_retry) ||
	    !sg_policy->next_freq || sg_policy->next_freq >= policy->max ||
	    cpumask_test_cpu(cpu, &sg_policy->retry_cpus))
		goto out;

	capacity = arch_scale_cpu_capacity(NULL, cpu);
	util = sugov_cpu_perf(rq, capacity, 0, NULL, 0);
	if (sugov_raw_freq(policy, util, capacity) <= sg_policy->next_freq)
		goto out;

	/* Later wakes share the same deadline, never postpone it. */
	if (cpumask_empty(&sg_policy->retry_cpus))
		hrtimer_start(&sg_policy->retry_timer, ns_to_ktime(delay),
			      HRTIMER_MODE_REL_PINNED);
	cpumask_set_cpu(cpu, &sg_policy->retry_cpus);
out:
	raw_spin_unlock(&sg_policy->update_lock);
}

static enum hrtimer_restart sugov_retry_up(struct hrtimer *timer)
{
	struct sugov_policy *sg_policy =
		container_of(timer, struct sugov_policy, retry_timer);
	struct cpufreq_policy *policy = sg_policy->policy;
	unsigned long util = 0, capacity = 1;
	unsigned int cpu, next_f;
	s64 delta_ns;
	u64 time;

	raw_spin_lock(&sg_policy->update_lock);
	/* An old callback can race cancellation followed by a new wakeup. */
	if (hrtimer_is_queued(timer) || cpumask_empty(&sg_policy->retry_cpus))
		goto out;

	/* Use the same clock as rq_clock(), not the hrtimer's absolute time. */
	time = sched_clock_cpu(policy->cpu);
	delta_ns = time - sg_policy->last_freq_update_time;
	if (!READ_ONCE(sg_policy->tunables->up_rate_retry) ||
	    delta_ns < sg_policy->up_rate_delay_ns ||
	    sg_policy->need_freq_update ||
	    sg_policy->next_freq >= policy->max ||
	    (policy->fast_switch_enabled &&
	     !cpufreq_can_do_remote_dvfs(policy)))
		goto clear;

	/* Recheck demand after sleeps, migrations and clamp changes. */
	for_each_cpu(cpu, &sg_policy->retry_cpus) {
		struct rq *rq = cpu_rq(cpu);
		unsigned long demand, cap;

		if (!READ_ONCE(rq->cfs.h_nr_runnable))
			continue;
		cap = arch_scale_cpu_capacity(NULL, cpu);
		demand = sugov_cpu_perf(rq, cap, 0, NULL, 0);
		if (demand * capacity > util * cap) {
			util = demand;
			capacity = cap;
		}
	}

	if (sugov_raw_freq(policy, util, capacity) <= sg_policy->next_freq)
		goto clear;

	next_f = get_next_freq(sg_policy, util, capacity);
	if (next_f > sg_policy->next_freq)
		sugov_update_commit(sg_policy, time, next_f);
	else if (next_f < sg_policy->next_freq)
		sg_policy->cached_raw_freq = UINT_MAX;
clear:
	cpumask_clear(&sg_policy->retry_cpus);
out:
	raw_spin_unlock(&sg_policy->update_lock);
	return HRTIMER_NORESTART;
}
#endif

#ifdef CONFIG_NO_HZ_COMMON
static bool sugov_cpu_is_busy(struct sugov_cpu *sg_cpu)
{
	unsigned long idle_calls = tick_nohz_get_idle_calls_cpu(sg_cpu->cpu);
	bool ret = idle_calls == sg_cpu->saved_idle_calls;

	sg_cpu->saved_idle_calls = idle_calls;
	return ret;
}
#else
static inline bool sugov_cpu_is_busy(struct sugov_cpu *sg_cpu) { return false; }
#endif /* CONFIG_NO_HZ_COMMON */

/*
 * Recompute immediately when DL bandwidth exceeds the last CPU floor.
 */
static inline void ignore_dl_rate_limit(struct sugov_cpu *sg_cpu,
				       struct sugov_policy *sg_policy)
{
	if (sg_cpu->bw_min < sg_cpu->max &&
	    cpu_bw_dl(cpu_rq(sg_cpu->cpu)) > sg_cpu->bw_min)
		sg_policy->need_freq_update = true;
}

static unsigned int sugov_next_freq_single(struct sugov_cpu *sg_cpu, u64 time)
{
	struct sugov_policy *sg_policy = sg_cpu->sg_policy;
	unsigned long util, max;
	unsigned int next_f;
	bool busy;

	/* Limits may have changed, don't skip frequency update */
	busy = sched_use_pelt() && !sg_policy->need_freq_update &&
	       sugov_cpu_is_busy(sg_cpu);

	util = sugov_get_util(sg_cpu, time);
	max = sg_cpu->max;
	next_f = get_next_freq(sg_policy, util, max);

	/* A busy CPU must still be able to follow a lower UCLAMP_MAX. */
	if (busy && next_f < sg_policy->next_freq &&
	    uclamp_rq_get(cpu_rq(sg_cpu->cpu), UCLAMP_MAX) >= max) {
		next_f = sg_policy->next_freq;
		sg_policy->cached_raw_freq = UINT_MAX;
	}

	return next_f;
}

static unsigned int sugov_next_freq_shared(struct sugov_cpu *sg_cpu, u64 time)
{
	struct sugov_policy *sg_policy = sg_cpu->sg_policy;
	struct cpufreq_policy *policy = sg_policy->policy;
	unsigned long util = 0, max = 1;
	unsigned int j;

	for_each_cpu(j, policy->cpus) {
		struct sugov_cpu *j_sg_cpu = &per_cpu(sugov_cpu, j);
		unsigned long j_util, j_max;
		s64 delta_ns = time - j_sg_cpu->last_update;

		/* PELT accounts for blocked FAIR load; only WALT expires. */
		if (!sched_use_pelt() && delta_ns >
		    sched_ravg_window + (sched_ravg_window >> 3))
			continue;

		j_util = sugov_get_util(j_sg_cpu, time);
		j_max = j_sg_cpu->max;
		if (j_util * max > j_max * util) {
			util = j_util;
			max = j_max;
		}
	}

	return get_next_freq(sg_policy, util, max);
}

static void sugov_update(struct update_util_data *hook, u64 time,
			 unsigned int flags)
{
	struct sugov_cpu *sg_cpu = container_of(hook, struct sugov_cpu, update_util);
	struct sugov_policy *sg_policy = sg_cpu->sg_policy;
	unsigned int next_f;

	if (flags & SCHED_CPUFREQ_PL)
		return;

	/* Single-CPU policies also share state with the worker. */
	raw_spin_lock(&sg_policy->update_lock);

	ignore_dl_rate_limit(sg_cpu, sg_policy);

	sugov_iowait_boost(sg_cpu, time, flags);
	sg_cpu->last_update = time;

	if (sugov_should_update_freq(sg_policy, time)) {
		if (sg_policy->shared)
			next_f = sugov_next_freq_shared(sg_cpu, time);
		else
			next_f = sugov_next_freq_single(sg_cpu, time);
		sugov_update_commit(sg_policy, time, next_f);
	}

	raw_spin_unlock(&sg_policy->update_lock);
}

static void sugov_work(struct kthread_work *work)
{
	struct sugov_policy *sg_policy = container_of(work, struct sugov_policy, work);
	unsigned long flags;
	unsigned int freq;

	mutex_lock(&sg_policy->work_lock);
	/*
	 * Take the latest target and clear the flag together. A request
	 * arriving after the snapshot must queue another worker run.
	 */
	raw_spin_lock_irqsave(&sg_policy->update_lock, flags);
	freq = sg_policy->next_freq;
	sg_policy->work_in_progress = false;
	raw_spin_unlock_irqrestore(&sg_policy->update_lock, flags);

	__cpufreq_driver_target(sg_policy->policy, freq, CPUFREQ_RELATION_L);
	mutex_unlock(&sg_policy->work_lock);
}

static void sugov_irq_work(struct irq_work *irq_work)
{
	struct sugov_policy *sg_policy;

	sg_policy = container_of(irq_work, struct sugov_policy, irq_work);

	kthread_queue_work(&sg_policy->worker, &sg_policy->work);
}

/************************** sysfs interface ************************/

static struct sugov_tunables *global_tunables;
static DEFINE_MUTEX(global_tunables_lock);

static inline struct sugov_tunables *to_sugov_tunables(struct gov_attr_set *attr_set)
{
	return container_of(attr_set, struct sugov_tunables, attr_set);
}

static void sugov_update_rate_limits(struct sugov_policy *sg_policy)
{
	struct sugov_tunables *tunables = sg_policy->tunables;
	/* Widen before multiplying, including on 32-bit platforms. */
	s64 up = (s64)tunables->up_rate_limit_us * NSEC_PER_USEC;
	s64 down = (s64)tunables->down_rate_limit_us * NSEC_PER_USEC;
	unsigned long flags;

	raw_spin_lock_irqsave(&sg_policy->update_lock, flags);
	if (sg_policy->up_rate_delay_ns != up)
		sugov_cancel_retry(sg_policy);
	WRITE_ONCE(sg_policy->up_rate_delay_ns, up);
	sg_policy->down_rate_delay_ns = down;
	sg_policy->min_rate_limit_ns = min(up, down);
	raw_spin_unlock_irqrestore(&sg_policy->update_lock, flags);
}

static ssize_t up_rate_limit_us_show(struct gov_attr_set *attr_set, char *buf)
{
	struct sugov_tunables *tunables = to_sugov_tunables(attr_set);

	return sprintf(buf, "%u\n", tunables->up_rate_limit_us);
}

static ssize_t down_rate_limit_us_show(struct gov_attr_set *attr_set, char *buf)
{
	struct sugov_tunables *tunables = to_sugov_tunables(attr_set);

	return sprintf(buf, "%u\n", tunables->down_rate_limit_us);
}

static ssize_t up_rate_limit_us_store(struct gov_attr_set *attr_set,
				      const char *buf, size_t count)
{
	struct sugov_tunables *tunables = to_sugov_tunables(attr_set);
	struct sugov_policy *sg_policy;
	unsigned int rate_limit_us;

	if (kstrtouint(buf, 10, &rate_limit_us))
		return -EINVAL;

	tunables->up_rate_limit_us = rate_limit_us;

	list_for_each_entry(sg_policy, &attr_set->policy_list, tunables_hook)
		sugov_update_rate_limits(sg_policy);

	return count;
}

static ssize_t down_rate_limit_us_store(struct gov_attr_set *attr_set,
					const char *buf, size_t count)
{
	struct sugov_tunables *tunables = to_sugov_tunables(attr_set);
	struct sugov_policy *sg_policy;
	unsigned int rate_limit_us;

	if (kstrtouint(buf, 10, &rate_limit_us))
		return -EINVAL;

	tunables->down_rate_limit_us = rate_limit_us;

	list_for_each_entry(sg_policy, &attr_set->policy_list, tunables_hook)
		sugov_update_rate_limits(sg_policy);

	return count;
}

static ssize_t iowait_boost_enable_show(struct gov_attr_set *attr_set,
					char *buf)
{
	struct sugov_tunables *tunables = to_sugov_tunables(attr_set);

	return sysfs_emit(buf, "%u\n",
			  READ_ONCE(tunables->iowait_boost_enable));
}

static ssize_t iowait_boost_enable_store(struct gov_attr_set *attr_set,
					 const char *buf, size_t count)
{
	struct sugov_tunables *tunables = to_sugov_tunables(attr_set);
	bool enable;

	if (kstrtobool(buf, &enable))
		return -EINVAL;

	WRITE_ONCE(tunables->iowait_boost_enable, enable);

	return count;
}

#ifdef HAVE_SUGOV_UP_RATE_RETRY
static ssize_t up_rate_retry_show(struct gov_attr_set *attr_set, char *buf)
{
	struct sugov_tunables *tunables = to_sugov_tunables(attr_set);

	return sysfs_emit(buf, "%u\n", READ_ONCE(tunables->up_rate_retry));
}

static ssize_t up_rate_retry_store(struct gov_attr_set *attr_set,
				   const char *buf, size_t count)
{
	struct sugov_tunables *tunables = to_sugov_tunables(attr_set);
	struct sugov_policy *sg_policy;
	bool enable;

	if (kstrtobool(buf, &enable))
		return -EINVAL;

	WRITE_ONCE(tunables->up_rate_retry, enable);
	if (!enable) {
		list_for_each_entry(sg_policy, &attr_set->policy_list,
				    tunables_hook) {
			raw_spin_lock_irq(&sg_policy->update_lock);
			sugov_cancel_retry(sg_policy);
			raw_spin_unlock_irq(&sg_policy->update_lock);
		}
	}
	return count;
}

static struct governor_attr up_rate_retry = __ATTR_RW(up_rate_retry);
#endif
static struct governor_attr up_rate_limit_us = __ATTR_RW(up_rate_limit_us);
static struct governor_attr down_rate_limit_us = __ATTR_RW(down_rate_limit_us);
static struct governor_attr iowait_boost_enable = __ATTR_RW(iowait_boost_enable);

static struct attribute *sugov_attributes[] = {
	&up_rate_limit_us.attr,
	&down_rate_limit_us.attr,
	&iowait_boost_enable.attr,
#ifdef HAVE_SUGOV_UP_RATE_RETRY
	&up_rate_retry.attr,
#endif
	NULL
};

static void sugov_tunables_free(struct kobject *kobj)
{
	struct gov_attr_set *attr_set = container_of(kobj, struct gov_attr_set, kobj);

	kfree(to_sugov_tunables(attr_set));
}

static struct kobj_type sugov_tunables_ktype = {
	.default_attrs = sugov_attributes,
	.sysfs_ops = &governor_sysfs_ops,
	.release = &sugov_tunables_free,
};

/********************** cpufreq governor interface *********************/

static struct cpufreq_governor schedutil_gov;

static struct sugov_policy *sugov_policy_alloc(struct cpufreq_policy *policy)
{
	struct sugov_policy *sg_policy;

	sg_policy = kzalloc(sizeof(*sg_policy), GFP_KERNEL);
	if (!sg_policy)
		return NULL;

	sg_policy->policy = policy;
	raw_spin_lock_init(&sg_policy->update_lock);
#ifdef HAVE_SUGOV_UP_RATE_RETRY
	hrtimer_init(&sg_policy->retry_timer, CLOCK_MONOTONIC,
		     HRTIMER_MODE_REL);
	sg_policy->retry_timer.function = sugov_retry_up;
#endif
	return sg_policy;
}

static void sugov_policy_free(struct sugov_policy *sg_policy)
{
	kfree(sg_policy);
}

static int sugov_kthread_create(struct sugov_policy *sg_policy)
{
	struct task_struct *thread;
	struct sched_param param = { .sched_priority = MAX_USER_RT_PRIO / 2 };
	struct cpufreq_policy *policy = sg_policy->policy;
	int ret;

	/* kthread only required for slow path */
	if (policy->fast_switch_enabled)
		return 0;

	kthread_init_work(&sg_policy->work, sugov_work);
	kthread_init_worker(&sg_policy->worker);
	thread = kthread_create(kthread_worker_fn, &sg_policy->worker,
				"sugov:%d",
				cpumask_first(policy->related_cpus));
	if (IS_ERR(thread)) {
		pr_err("failed to create sugov thread: %ld\n", PTR_ERR(thread));
		return PTR_ERR(thread);
	}

	ret = sched_setscheduler_nocheck(thread, SCHED_FIFO, &param);
	if (ret) {
		kthread_stop(thread);
		pr_warn("%s: failed to set SCHED_FIFO\n", __func__);
		return ret;
	}

	sg_policy->thread = thread;

	/* Kthread is bound to all CPUs by default */
	if (!policy->dvfs_possible_from_any_cpu)
		kthread_bind_mask(thread, policy->related_cpus);

	init_irq_work(&sg_policy->irq_work, sugov_irq_work);
	mutex_init(&sg_policy->work_lock);

	wake_up_process(thread);

	return 0;
}

static void sugov_kthread_stop(struct sugov_policy *sg_policy)
{
	/* kthread only required for slow path */
	if (sg_policy->policy->fast_switch_enabled)
		return;

	kthread_flush_worker(&sg_policy->worker);
	kthread_stop(sg_policy->thread);
	mutex_destroy(&sg_policy->work_lock);
}

static struct sugov_tunables *sugov_tunables_alloc(struct sugov_policy *sg_policy)
{
	struct sugov_tunables *tunables;

	tunables = kzalloc(sizeof(*tunables), GFP_KERNEL);
	if (tunables) {
		gov_attr_set_init(&tunables->attr_set, &sg_policy->tunables_hook);
		if (!have_governor_per_policy())
			global_tunables = tunables;
	}
	return tunables;
}

static void sugov_tunables_save(struct cpufreq_policy *policy,
		struct sugov_tunables *tunables)
{
	int cpu;
	struct sugov_tunables *cached = per_cpu(cached_tunables, policy->cpu);

	if (!have_governor_per_policy())
		return;

	if (!cached) {
		cached = kzalloc(sizeof(*tunables), GFP_KERNEL);
		if (!cached) {
			pr_warn("Couldn't allocate tunables for caching\n");
			return;
		}
		for_each_cpu(cpu, policy->related_cpus)
			per_cpu(cached_tunables, cpu) = cached;
	}

	cached->up_rate_limit_us = tunables->up_rate_limit_us;
	cached->down_rate_limit_us = tunables->down_rate_limit_us;
	cached->iowait_boost_enable = tunables->iowait_boost_enable;
	cached->up_rate_retry = tunables->up_rate_retry;
}

static void sugov_clear_global_tunables(void)
{
	if (!have_governor_per_policy())
		global_tunables = NULL;
}

static void sugov_tunables_restore(struct cpufreq_policy *policy)
{
	struct sugov_policy *sg_policy = policy->governor_data;
	struct sugov_tunables *tunables = sg_policy->tunables;
	struct sugov_tunables *cached = per_cpu(cached_tunables, policy->cpu);

	if (!cached)
		return;

	tunables->up_rate_limit_us = cached->up_rate_limit_us;
	tunables->down_rate_limit_us = cached->down_rate_limit_us;
	tunables->iowait_boost_enable = cached->iowait_boost_enable;
	tunables->up_rate_retry = cached->up_rate_retry;
}

static int sugov_init(struct cpufreq_policy *policy)
{
	struct sugov_policy *sg_policy;
	struct sugov_tunables *tunables;
	int ret = 0;

	/* State should be equivalent to EXIT */
	if (policy->governor_data)
		return -EBUSY;

	cpufreq_enable_fast_switch(policy);

	sg_policy = sugov_policy_alloc(policy);
	if (!sg_policy) {
		ret = -ENOMEM;
		goto disable_fast_switch;
	}

	ret = sugov_kthread_create(sg_policy);
	if (ret)
		goto free_sg_policy;

	mutex_lock(&global_tunables_lock);

	if (global_tunables) {
		if (WARN_ON(have_governor_per_policy())) {
			ret = -EINVAL;
			goto stop_kthread;
		}
		policy->governor_data = sg_policy;
		sg_policy->tunables = global_tunables;

		gov_attr_set_get(&global_tunables->attr_set, &sg_policy->tunables_hook);
		goto out;
	}

	tunables = sugov_tunables_alloc(sg_policy);
	if (!tunables) {
		ret = -ENOMEM;
		goto stop_kthread;
	}

	if (policy->up_transition_delay_us && policy->down_transition_delay_us) {
		tunables->up_rate_limit_us = policy->up_transition_delay_us;
		tunables->down_rate_limit_us = policy->down_transition_delay_us;
	} else {
		unsigned int lat = policy->cpuinfo.transition_latency / NSEC_PER_USEC;

		tunables->up_rate_limit_us = LATENCY_MULTIPLIER;
		if (lat)
			tunables->up_rate_limit_us *= lat;
		tunables->down_rate_limit_us = tunables->up_rate_limit_us;
	}

	tunables->iowait_boost_enable = false;
	tunables->up_rate_retry = true;

	policy->governor_data = sg_policy;
	sg_policy->tunables = tunables;

	sugov_tunables_restore(policy);

	ret = kobject_init_and_add(&tunables->attr_set.kobj,
				   &sugov_tunables_ktype,
				   get_governor_parent_kobj(policy), "%s",
				   schedutil_gov.name);
	if (ret)
		goto fail;

out:
	mutex_unlock(&global_tunables_lock);
	return 0;

fail:
	policy->governor_data = NULL;
	sugov_clear_global_tunables();

stop_kthread:
	sugov_kthread_stop(sg_policy);
	mutex_unlock(&global_tunables_lock);

free_sg_policy:
	sugov_policy_free(sg_policy);

disable_fast_switch:
	cpufreq_disable_fast_switch(policy);

	pr_err("initialization failed (error %d)\n", ret);
	return ret;
}

static void sugov_exit(struct cpufreq_policy *policy)
{
	struct sugov_policy *sg_policy = policy->governor_data;
	struct sugov_tunables *tunables = sg_policy->tunables;
	unsigned int count;

	mutex_lock(&global_tunables_lock);

	/* Save tunables before last owner release it in gov_attr_set_put() */
	if (tunables->attr_set.usage_count == 1)
		sugov_tunables_save(policy, tunables);

	count = gov_attr_set_put(&tunables->attr_set, &sg_policy->tunables_hook);
	policy->governor_data = NULL;
	if (!count)
		sugov_clear_global_tunables();

	mutex_unlock(&global_tunables_lock);

	sugov_kthread_stop(sg_policy);
	sugov_policy_free(sg_policy);
	cpufreq_disable_fast_switch(policy);
}

static int sugov_start(struct cpufreq_policy *policy)
{
	struct sugov_policy *sg_policy = policy->governor_data;
	unsigned int cpu;

	/* Serialize with both rate limit stores in governor_store(). */
	mutex_lock(&sg_policy->tunables->attr_set.update_lock);
	sugov_update_rate_limits(sg_policy);
	mutex_unlock(&sg_policy->tunables->attr_set.update_lock);

	sg_policy->last_freq_update_time = 0;
	sg_policy->shared = policy_is_shared(policy);
	sg_policy->next_freq = 0;
	sg_policy->work_in_progress = false;
	sg_policy->limits_changed = false;
	sg_policy->need_freq_update = false;
	sg_policy->cached_raw_freq = UINT_MAX;

	for_each_cpu(cpu, policy->cpus) {
		struct sugov_cpu *sg_cpu = &per_cpu(sugov_cpu, cpu);

		memset(sg_cpu, 0, sizeof(*sg_cpu));
		sg_cpu->cpu = cpu;
		sg_cpu->max = arch_scale_cpu_capacity(NULL, cpu);
		sg_cpu->sg_policy = sg_policy;
		sg_cpu->iowait_boost_max = policy->cpuinfo.max_freq;
	}

	for_each_cpu(cpu, policy->cpus) {
		struct sugov_cpu *sg_cpu = &per_cpu(sugov_cpu, cpu);

		cpufreq_add_update_util_hook(cpu, &sg_cpu->update_util,
					     sugov_update);
	}
	return 0;
}

static void sugov_stop(struct cpufreq_policy *policy)
{
	struct sugov_policy *sg_policy = policy->governor_data;
	unsigned int cpu;

	for_each_cpu(cpu, policy->cpus)
		cpufreq_remove_update_util_hook(cpu);

	synchronize_sched();

#ifdef HAVE_SUGOV_UP_RATE_RETRY
	/* Drain the last potential producer of IRQ work before its consumer. */
	hrtimer_cancel(&sg_policy->retry_timer);
	raw_spin_lock_irq(&sg_policy->update_lock);
	cpumask_clear(&sg_policy->retry_cpus);
	raw_spin_unlock_irq(&sg_policy->update_lock);
#endif
	if (!policy->fast_switch_enabled) {
		irq_work_sync(&sg_policy->irq_work);
		kthread_cancel_work_sync(&sg_policy->work);
	}
}

static void sugov_limits(struct cpufreq_policy *policy)
{
	struct sugov_policy *sg_policy = policy->governor_data;
	unsigned int ret;
	int cpu;

	if (!policy->fast_switch_enabled) {
		mutex_lock(&sg_policy->work_lock);
		cpufreq_policy_apply_limits(policy);
		mutex_unlock(&sg_policy->work_lock);
	} else {
		raw_spin_lock_irq(&sg_policy->update_lock);
		ret = cpufreq_policy_apply_limits_fast(policy);
		if (ret && policy->cur != ret) {
			policy->cur = ret;
			for_each_cpu(cpu, policy->cpus)
				trace_cpu_frequency(ret, cpu);
		}
		raw_spin_unlock_irq(&sg_policy->update_lock);
	}

	/* Publish policy limits before sugov_should_update_freq() sees them. */
	smp_wmb();
	WRITE_ONCE(sg_policy->limits_changed, true);
}

static struct cpufreq_governor schedutil_gov = {
	.name = "schedutil",
	.owner = THIS_MODULE,
	.init = sugov_init,
	.exit = sugov_exit,
	.start = sugov_start,
	.stop = sugov_stop,
	.limits = sugov_limits,
};

#ifdef CONFIG_CPU_FREQ_DEFAULT_GOV_SCHEDUTIL
struct cpufreq_governor *cpufreq_default_governor(void)
{
	return &schedutil_gov;
}
#endif

static int __init sugov_register(void)
{
	return cpufreq_register_governor(&schedutil_gov);
}
fs_initcall(sugov_register);
