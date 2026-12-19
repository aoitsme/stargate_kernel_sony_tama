/*
 * Burst-Oriented Response Enhancer (BORE) CPU Scheduler
 * Copyright (C) 2021-2025 Masahito Suzuki <firelzrd@gmail.com>
 */
#include <linux/cpuset.h>
#include <linux/sched/bore.h>
#include <linux/sysctl.h>
#include "sched.h"

DEFINE_STATIC_KEY_TRUE(sched_bore_key);
u8 __read_mostly sched_bore = 1;
u8 __read_mostly sched_burst_inherit_type = 2;
u8 __read_mostly sched_burst_protect_slice_lv = 1;
u8 __read_mostly sched_burst_smoothness = 1;
u8 __read_mostly sched_burst_penalty_offset = 24;
uint __read_mostly sched_burst_penalty_scale = 1536;
uint __read_mostly sched_burst_cache_lifetime = 75000000;
uint __read_mostly sched_credit_cap_us = 16000;

static int maxval_prio = 39;
static int __maybe_unused maxval_6_bits = 63;
static int __maybe_unused maxval_12_bits = 4095;
static int __maybe_unused maxval_1_million = 1000000;

#define MAX_BURST_PENALTY ((40U << 8) - 1)
#define BURST_CACHE_SAMPLE_LIMIT 63
#define BURST_CACHE_SCAN_LIMIT (BURST_CACHE_SAMPLE_LIMIT * 2)
#define BURST_CACHE_THREAD_LIMIT 126

static u32 bore_reciprocal_lut[BURST_CACHE_SAMPLE_LIMIT + 1];

DEFINE_STATIC_KEY_TRUE(sched_burst_inherit_key);
DEFINE_STATIC_KEY_TRUE(sched_burst_ancestor_key);
DEFINE_STATIC_KEY_TRUE(sched_burst_protect_slice_cond_key);
DEFINE_STATIC_KEY_FALSE(sched_burst_protect_slice_prefer_key);
/* The default credit cap is nonzero; avoid early-boot text patching. */
DEFINE_STATIC_KEY_TRUE(sched_credit_key);

static inline u32 log2p1_u64_u32fp(u64 v, u8 fp)
{
	int clz, exponent;
	u32 mantissa;

	if (unlikely(!v))
		return 0;
	clz = __builtin_clzll(v);
	exponent = 64 - clz;
	mantissa = (u32)((v << clz) << 1 >> (64 - fp));
	return exponent << fp | mantissa;
}

void bore_note_sleep(struct task_struct *p, u64 now)
{
	p->bore.credit_sleep = now;
}

u64 bore_credit_ns(struct task_struct *p)
{
	u64 cap = (u64)sched_credit_cap_us * 1000ULL;
	u64 slept = 0, credit = 0;

	if (p->bore.credit_sleep) {
		slept = rq_clock(task_rq(p)) - p->bore.credit_sleep;
		if ((s64)slept > 0) {
			p->bore.credit_sleep = 0;
			credit = slept < cap ? slept : cap;
		}
	}
	return credit;
}

static inline u32 calc_burst_penalty(u64 burst_time)
{
	u32 greed = log2p1_u64_u32fp(burst_time, 8);
	u32 tolerance = sched_burst_penalty_offset << 8;
	s32 diff = (s32)(greed - tolerance);
	u32 penalty = diff & ~(diff >> 31);
	u32 scaled_penalty = penalty * sched_burst_penalty_scale >> 10;
	s32 overflow = scaled_penalty - MAX_BURST_PENALTY;

	return scaled_penalty - (overflow & ~(overflow >> 31));
}

static inline u64 rescale_slice(u64 delta, u8 old_prio, u8 new_prio)
{
	u64 unscaled;

	unscaled = mul_u64_u32_shr(delta, sched_prio_to_weight[old_prio], 10);
	return mul_u64_u32_shr(unscaled, sched_prio_to_wmult[new_prio], 22);
}

static inline u32 binary_smooth(u32 new, u32 old)
{
	u32 is_growing = new > old;
	u32 increment = (new - old) * is_growing;
	u32 shift = sched_burst_smoothness;
	u32 smoothed = old + ((increment + (1U << shift) - 1) >> shift);

	return (new & ~(-is_growing)) | (smoothed & (-is_growing));
}

static void reweight_task_by_prio(struct task_struct *p, int prio)
{
	struct load_weight lw;
	bool stop_update = p->bore.stop_update;

	if (idle_policy(p->policy))
		return;
	lw.weight = scale_load(sched_prio_to_weight[prio]);
	lw.inv_weight = sched_prio_to_wmult[prio];
	if (p->se.load.weight == lw.weight &&
	    p->se.load.inv_weight == lw.inv_weight)
		return;
	p->bore.stop_update = true;
	reweight_task(p, &lw);
	p->bore.stop_update = stop_update;
}

u8 effective_prio_bore(struct task_struct *p)
{
	int prio = p->static_prio - MAX_RT_PRIO;
	s32 diff;

	if (static_branch_likely(&sched_bore_key))
		prio += bore_score(p);
	prio &= ~(prio >> 31);
	diff = prio - maxval_prio;
	prio -= diff & ~(diff >> 31);
	return (u8)prio;
}

static void update_penalty(struct task_struct *p)
{
	struct bore_ctx *ctx = &p->bore;
	u8 prev_prio = effective_prio_bore(p), new_prio;
	s32 diff = (s32)ctx->curr_penalty - (s32)ctx->prev_penalty;
	u16 max_val = ctx->curr_penalty - (diff & (diff >> 31));
	u32 is_kthread = !!(p->flags & PF_KTHREAD);

	ctx->penalty = max_val & -(s32)(!is_kthread);
	new_prio = effective_prio_bore(p);
	if (new_prio != prev_prio)
		reweight_task_by_prio(p, new_prio);
}

void update_curr_bore(struct task_struct *p, u64 delta_exec)
{
	struct bore_ctx *ctx = &p->bore;
	u32 curr_penalty;

	if (ctx->stop_update)
		return;
	ctx->burst_time += delta_exec;
	curr_penalty = ctx->curr_penalty = calc_burst_penalty(ctx->burst_time);
	if (curr_penalty > ctx->prev_penalty)
		update_penalty(p);
}

void restart_burst_bore(struct task_struct *p)
{
	struct bore_ctx *ctx = &p->bore;

	ctx->prev_penalty = binary_smooth(ctx->curr_penalty, ctx->prev_penalty);
	ctx->curr_penalty = 0;
	ctx->burst_time = 0;
	update_penalty(p);
}

void restart_burst_rescale_deadline_bore(struct task_struct *p)
{
	struct sched_entity *se = &p->se;
	s64 vscaled, vremain = se->deadline - se->vruntime;
	u8 old_prio = effective_prio_bore(p), new_prio;

	restart_burst_bore(p);
	new_prio = effective_prio_bore(p);
	if (old_prio > new_prio) {
		vscaled = rescale_slice(abs(vremain), old_prio, new_prio);
		if (unlikely(vremain < 0))
			vscaled = -vscaled;
		se->deadline = se->vruntime + vscaled;
	}
}

static inline bool task_is_bore_eligible(struct task_struct *p)
{
	return p && p->sched_class == &fair_sched_class && !p->exit_state;
}

#define for_each_child_task(p, t) \
	list_for_each_entry(t, &(p)->children, sibling)

static bool has_more_children(struct task_struct *p, u32 limit)
{
	struct task_struct *thread = p, *child;
	u32 count = 0, thread_count = 0;

	do {
		for_each_child_task(thread, child) {
			if (READ_ONCE(child->real_parent) != thread)
				break;
			if (++count > limit)
				return true;
		}
		thread = next_thread(thread);
	} while (thread != p && ++thread_count < BURST_CACHE_THREAD_LIMIT);

	return false;
}

static inline bool burst_cache_expired(struct bore_bc *bc, u64 now)
{
	struct bore_bc bc_val = { .value = READ_ONCE(bc->value) };
	u64 timestamp = (u64)bc_val.timestamp << BORE_BC_TIMESTAMP_SHIFT;

	return now - timestamp > (u64)sched_burst_cache_lifetime;
}

static void update_burst_cache(struct bore_bc *bc, struct task_struct *p,
			       u32 count, u32 total, u64 now)
{
	u32 average = count == 1 ? total :
		(u32)(((u64)total * bore_reciprocal_lut[count]) >> 32);
	struct bore_bc new_bc = {
		.penalty = max_t(u32, average, p->bore.penalty),
		.timestamp = now >> BORE_BC_TIMESTAMP_SHIFT,
	};

	WRITE_ONCE(bc->value, new_bc.value);
}

static void update_subtree_cache(struct task_struct *p, bool use_leaves,
				 u64 now)
{
	struct task_struct *leader = p->group_leader;
	struct task_struct *thread = p, *child;
	u32 count = 0, total = 0, scan_count = 0, thread_count = 0;

	do {
		for_each_child_task(thread, child) {
			struct task_struct *sample = child;

			if (READ_ONCE(child->real_parent) != thread)
				break;
			if (count >= BURST_CACHE_SAMPLE_LIMIT ||
			    scan_count++ >= BURST_CACHE_SCAN_LIMIT)
				goto done;

			if (use_leaves) {
				struct task_struct *next;

				while ((next = list_first_entry_or_null(
						&sample->children, struct task_struct,
						sibling)))
					sample = next;
			}

			if (!task_is_bore_eligible(sample))
				continue;
			count++;
			total += READ_ONCE(sample->bore.penalty);
		}
		thread = next_thread(thread);
	} while (thread != p && ++thread_count < BURST_CACHE_THREAD_LIMIT);
done:
	update_burst_cache(&leader->bore.subtree, leader, count, total, now);
}

static u32 inherit_from_parent(struct task_struct *parent,
			       u64 clone_flags, u64 now)
{
	struct bore_bc bc_val, *bc;

	if (clone_flags & CLONE_PARENT)
		parent = parent->real_parent;
	bc = &parent->group_leader->bore.subtree;
	if (burst_cache_expired(bc, now))
		update_subtree_cache(parent, false, now);
	bc_val.value = READ_ONCE(bc->value);
	return bc_val.penalty;
}

static u32 inherit_from_ancestor_hub(struct task_struct *parent,
				     u64 clone_flags, u64 now)
{
	struct bore_bc bc_val, *bc;
	struct task_struct *ancestor = parent, *next;
	u32 known_children = 0;

	if (clone_flags & CLONE_PARENT) {
		ancestor = ancestor->real_parent;
		known_children = 1;
	}
	while ((next = READ_ONCE(ancestor->real_parent)) != ancestor &&
	       burst_cache_expired(&ancestor->group_leader->bore.subtree, now) &&
	       !has_more_children(ancestor, known_children)) {
		ancestor = next;
		known_children = 1;
	}
	bc = &ancestor->group_leader->bore.subtree;
	if (burst_cache_expired(bc, now))
		update_subtree_cache(ancestor, true, now);
	bc_val.value = READ_ONCE(bc->value);
	return bc_val.penalty;
}

static u32 inherit_from_thread_group(struct task_struct *p, u64 now)
{
	struct bore_bc bc_val;
	struct task_struct *leader = p->group_leader;
	struct bore_bc *bc = &leader->bore.group;

	if (burst_cache_expired(bc, now)) {
		struct task_struct *sibling;
		u32 count = 0, total = 0, scan_count = 0;

		for_each_thread(leader, sibling) {
			if (count >= BURST_CACHE_SAMPLE_LIMIT ||
			    scan_count++ >= BURST_CACHE_SCAN_LIMIT)
				break;
			if (!task_is_bore_eligible(sibling))
				continue;
			count++;
			total += READ_ONCE(sibling->bore.penalty);
		}
		update_burst_cache(bc, leader, count, total, now);
	}
	bc_val.value = READ_ONCE(bc->value);
	return bc_val.penalty;
}

void task_fork_bore(struct task_struct *p, struct task_struct *parent,
		    u64 clone_flags, u64 now)
{
	struct bore_ctx *ctx = &p->bore;
	u32 inherited_penalty;

	if (!static_branch_likely(&sched_bore_key) || !task_is_bore_eligible(p))
		return;
	/* exec and reparenting still use ordinary list operations in 4.9. */
	read_lock(&tasklist_lock);
	if (clone_flags & CLONE_THREAD)
		inherited_penalty = inherit_from_thread_group(parent, now);
	else if (static_branch_likely(&sched_burst_inherit_key))
		inherited_penalty = static_branch_likely(&sched_burst_ancestor_key) ?
			inherit_from_ancestor_hub(parent, clone_flags, now) :
			inherit_from_parent(parent, clone_flags, now);
	else
		inherited_penalty = 0;
	ctx->prev_penalty = max_t(u32, READ_ONCE(parent->bore.prev_penalty),
				  inherited_penalty);
	ctx->burst_time = 0;
	ctx->curr_penalty = 0;
	ctx->credit_sleep = 0;
	ctx->stop_update = false;
	ctx->futex_waiting = false;
	ctx->subtree.value = 0;
	ctx->group.value = 0;
	ctx->penalty = p->flags & PF_KTHREAD ? 0 : ctx->prev_penalty;
	read_unlock(&tasklist_lock);
}

void reset_task_bore(struct task_struct *p)
{
	memset(&p->bore, 0, sizeof(p->bore));
}

#ifdef CONFIG_SYSCTL
static void update_inherit_type(void)
{
	bool inherit = sched_burst_inherit_type != 0;
	bool ancestor = sched_burst_inherit_type == 2;

	if (inherit && !static_branch_likely(&sched_burst_inherit_key))
		static_branch_enable(&sched_burst_inherit_key);
	else if (!inherit && static_branch_likely(&sched_burst_inherit_key))
		static_branch_disable(&sched_burst_inherit_key);
	if (ancestor && !static_branch_likely(&sched_burst_ancestor_key))
		static_branch_enable(&sched_burst_ancestor_key);
	else if (!ancestor && static_branch_likely(&sched_burst_ancestor_key))
		static_branch_disable(&sched_burst_ancestor_key);

}
#endif

void __init sched_init_bore(void)
{
	int i;

	pr_info("%s %s by %s\n", SCHED_BORE_PROGNAME,
		SCHED_BORE_VERSION, SCHED_BORE_AUTHOR);
	for (i = 1; i <= BURST_CACHE_SAMPLE_LIMIT; i++)
		bore_reciprocal_lut[i] = (u32)div64_u64(0xffffffffULL + i, i);
	reset_task_bore(&init_task);
}

#ifdef CONFIG_SYSCTL
static void readjust_all_task_weights(void)
{
	struct task_struct *group, *task;
	struct rq *rq;
	struct rq_flags rf;

	read_lock(&tasklist_lock);
	for_each_process_thread(group, task) {
		rq = task_rq_lock(task, &rf);
		/* New tasks refresh their initial weight before PELT attachment. */
		if (task_is_bore_eligible(task) && task->state != TASK_NEW) {
			update_rq_clock(rq);
			reweight_task_by_prio(task, effective_prio_bore(task));
		}
		task_rq_unlock(rq, task, &rf);
	}
	read_unlock(&tasklist_lock);
}

static int zero, one = 1, two = 2, three = 3;
static DEFINE_MUTEX(bore_sysctl_mutex);

/* The 4.9 integer handler operates on int-sized storage, never on u8. */
static int bore_proc_u8(struct ctl_table *table,
		int write, void __user *buffer, size_t *lenp, loff_t *ppos)
{
	int value = READ_ONCE(*(u8 *)table->data);
	struct ctl_table tmp = *table;
	int ret;

	tmp.data = &value;
	tmp.maxlen = sizeof(value);
	ret = proc_dointvec_minmax(&tmp, write, buffer, lenp, ppos);
	if (!ret && write)
		WRITE_ONCE(*(u8 *)table->data, value);
	return ret;
}

static int bore_proc_uint(struct ctl_table *table,
		int write, void __user *buffer, size_t *lenp, loff_t *ppos)
{
	unsigned int value = READ_ONCE(*(unsigned int *)table->data);
	struct ctl_table tmp = *table;
	int ret;

	tmp.data = &value;
	ret = proc_douintvec(&tmp, write, buffer, lenp, ppos);
	if (!ret && write) {
		if ((table->extra1 && value < *(unsigned int *)table->extra1) ||
		    (table->extra2 && value > *(unsigned int *)table->extra2))
			return -EINVAL;
		WRITE_ONCE(*(unsigned int *)table->data, value);
	}
	return ret;
}

static int sched_bore_update_handler(struct ctl_table *table,
		int write, void __user *buffer, size_t *lenp, loff_t *ppos)
{
	int ret;

	mutex_lock(&bore_sysctl_mutex);
	if (table->maxlen == sizeof(u8))
		ret = bore_proc_u8(table, write, buffer, lenp, ppos);
	else
		ret = bore_proc_uint(table, write, buffer, lenp, ppos);
	if (ret || !write)
		goto out;
	if (table->data == &sched_bore) {
		if (sched_bore && !static_branch_likely(&sched_bore_key))
			static_branch_enable(&sched_bore_key);
		else if (!sched_bore && static_branch_likely(&sched_bore_key))
			static_branch_disable(&sched_bore_key);
		readjust_all_task_weights();
	} else if (table->data == &sched_burst_inherit_type) {
		update_inherit_type();
	} else if (table->data == &sched_burst_protect_slice_lv) {
		if ((sched_burst_protect_slice_lv == 1 ||
		     sched_burst_protect_slice_lv == 2) &&
		    !static_branch_likely(&sched_burst_protect_slice_cond_key))
			static_branch_enable(&sched_burst_protect_slice_cond_key);
		else if (sched_burst_protect_slice_lv != 1 &&
			 sched_burst_protect_slice_lv != 2 &&
			 static_branch_likely(&sched_burst_protect_slice_cond_key))
			static_branch_disable(&sched_burst_protect_slice_cond_key);
		if (sched_burst_protect_slice_lv >= 2 &&
		    !static_branch_likely(&sched_burst_protect_slice_prefer_key))
			static_branch_enable(&sched_burst_protect_slice_prefer_key);
		else if (sched_burst_protect_slice_lv < 2 &&
			 static_branch_likely(&sched_burst_protect_slice_prefer_key))
			static_branch_disable(&sched_burst_protect_slice_prefer_key);
	} else if (table->data == &sched_credit_cap_us) {
		if (sched_credit_cap_us &&
		    !static_branch_likely(&sched_credit_key))
			static_branch_enable(&sched_credit_key);
		else if (!sched_credit_cap_us &&
			 static_branch_likely(&sched_credit_key))
			static_branch_disable(&sched_credit_key);
	}
out:
	mutex_unlock(&bore_sysctl_mutex);
	return ret;
}

static struct ctl_table sched_bore_sysctls[] = {
	{
		.procname = "sched_bore",
		.data = &sched_bore,
		.maxlen = sizeof(u8),
		.mode = 0644,
		.proc_handler = sched_bore_update_handler,
		.extra1 = &zero,
		.extra2 = &one,
	}, {
		.procname = "sched_burst_inherit_type",
		.data = &sched_burst_inherit_type,
		.maxlen = sizeof(u8),
		.mode = 0644,
		.proc_handler = sched_bore_update_handler,
		.extra1 = &zero,
		.extra2 = &two,
	}, {
		.procname = "sched_burst_smoothness",
		.data = &sched_burst_smoothness,
		.maxlen = sizeof(u8),
		.mode = 0644,
		.proc_handler = bore_proc_u8,
		.extra1 = &zero,
		.extra2 = &three,
	}, {
		.procname = "sched_burst_penalty_offset",
		.data = &sched_burst_penalty_offset,
		.maxlen = sizeof(u8),
		.mode = 0644,
		.proc_handler = bore_proc_u8,
		.extra1 = &zero,
		.extra2 = &maxval_6_bits,
	}, {
		.procname = "sched_burst_penalty_scale",
		.data = &sched_burst_penalty_scale,
		.maxlen = sizeof(uint),
		.mode = 0644,
		.proc_handler = bore_proc_uint,
		.extra1 = &zero,
		.extra2 = &maxval_12_bits,
	}, {
		.procname = "sched_burst_cache_lifetime",
		.data = &sched_burst_cache_lifetime,
		.maxlen = sizeof(uint),
		.mode = 0644,
		.proc_handler = proc_douintvec,
	}, {
		.procname = "sched_burst_protect_slice_lv",
		.data = &sched_burst_protect_slice_lv,
		.maxlen = sizeof(u8),
		.mode = 0644,
		.proc_handler = sched_bore_update_handler,
		.extra1 = &zero,
		.extra2 = &three,
	}, {
		.procname = "sched_credit_cap_us",
		.data = &sched_credit_cap_us,
		.maxlen = sizeof(uint),
		.mode = 0644,
		.proc_handler = sched_bore_update_handler,
		.extra1 = &zero,
		.extra2 = &maxval_1_million,
	}, {}
};

static int __init sched_bore_sysctl_init(void)
{
	return register_sysctl("kernel", sched_bore_sysctls) ? 0 : -ENOMEM;
}
late_initcall(sched_bore_sysctl_init);
#endif /* CONFIG_SYSCTL */
