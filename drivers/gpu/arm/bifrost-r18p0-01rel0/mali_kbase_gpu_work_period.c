// SPDX-License-Identifier: GPL-2.0
/*
 * Per UID GPU active time, reported through power/gpu_work_period
 *
 * An atom counts as running from the moment it is the head of its job slot
 * and submitted, until it leaves the slot. An atom queued behind the head is
 * not running yet. The time with at least one running atom of a UID is its
 * active time, so parallel work on several slots is not counted twice.
 *
 * Each UID has at most one open period, which ends one second after it
 * started. The periods are closed lazily by the next event of the UID and by
 * a work item, so every period is emitted within about a second of its end.
 * All of it happens under one lock, which keeps the periods of a UID ordered.
 */

#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#include <mali_kbase.h>
#include "mali_kbase_gpu_work_period.h"
#include "mali_power_gpu_work_period_trace.h"

/* There is a single GPU */
#define KBASE_GPU_WORK_GPU_ID 0
#define KBASE_GPU_WORK_FLUSH_MS 500

static void kbase_gpu_work_emit(u32 uid, u64 start, u64 end, u64 active)
{
	if (!active)
		return;

	trace_gpu_work_period(KBASE_GPU_WORK_GPU_ID, uid, start, end,
			min(active, end - start));
}

/* Close the periods of @u that ended before @now, lock held */
static void kbase_gpu_work_roll(struct kbase_gpu_work_uid *u, u64 now)
{
	while (u->period_start && now - u->period_start >= NSEC_PER_SEC) {
		u64 end = u->period_start + NSEC_PER_SEC;
		u64 active = u->active_ns;

		if (u->nr_running) {
			active += end - u->active_since;
			u->active_since = end;
		}
		kbase_gpu_work_emit(u->uid, u->period_start, end, active);

		u->active_ns = 0;
		u->period_start = u->nr_running ? end : 0;
	}
}

static void kbase_gpu_work_flush(struct work_struct *work)
{
	struct kbase_gpu_work *gw = container_of(to_delayed_work(work),
			struct kbase_gpu_work, work);
	struct kbase_gpu_work_uid *u;
	unsigned long flags;
	bool open = false;
	u64 now;

	spin_lock_irqsave(&gw->lock, flags);
	now = ktime_get_raw_ns();
	list_for_each_entry(u, &gw->uids, link) {
		kbase_gpu_work_roll(u, now);
		if (u->period_start)
			open = true;
	}
	spin_unlock_irqrestore(&gw->lock, flags);

	if (open)
		schedule_delayed_work(&gw->work,
				msecs_to_jiffies(KBASE_GPU_WORK_FLUSH_MS));
}

void kbase_gpu_work_period_init(struct kbase_device *kbdev)
{
	struct kbase_gpu_work *gw = &kbdev->gpu_work;

	spin_lock_init(&gw->lock);
	INIT_LIST_HEAD(&gw->uids);
	INIT_DELAYED_WORK(&gw->work, kbase_gpu_work_flush);
}

void kbase_gpu_work_period_term(struct kbase_device *kbdev)
{
	cancel_delayed_work_sync(&kbdev->gpu_work.work);
	WARN_ON(!list_empty(&kbdev->gpu_work.uids));
}

int kbase_gpu_work_period_ctx_init(struct kbase_context *kctx)
{
	struct kbase_gpu_work *gw = &kctx->kbdev->gpu_work;
	struct kbase_gpu_work_uid *u, *spare;
	unsigned long flags;

	spare = kzalloc(sizeof(*spare), GFP_KERNEL);
	if (!spare)
		return -ENOMEM;

	spin_lock_irqsave(&gw->lock, flags);
	list_for_each_entry(u, &gw->uids, link) {
		if (u->uid == kctx->uid)
			goto found;
	}
	u = spare;
	spare = NULL;
	u->uid = kctx->uid;
	list_add(&u->link, &gw->uids);
found:
	u->refs++;
	kctx->work_uid = u;
	spin_unlock_irqrestore(&gw->lock, flags);

	kfree(spare);
	return 0;
}

void kbase_gpu_work_period_ctx_term(struct kbase_context *kctx)
{
	struct kbase_gpu_work *gw = &kctx->kbdev->gpu_work;
	struct kbase_gpu_work_uid *u = kctx->work_uid;
	unsigned long flags;
	u64 now;

	if (!u)
		return;

	spin_lock_irqsave(&gw->lock, flags);
	kctx->work_uid = NULL;
	if (--u->refs) {
		spin_unlock_irqrestore(&gw->lock, flags);
		return;
	}

	now = ktime_get_raw_ns();
	kbase_gpu_work_roll(u, now);
	WARN_ON(u->nr_running);
	if (u->period_start)
		kbase_gpu_work_emit(u->uid, u->period_start, now,
				u->active_ns);
	list_del(&u->link);
	spin_unlock_irqrestore(&gw->lock, flags);

	kfree(u);
}

void kbase_gpu_work_period_atom_start(struct kbase_device *kbdev,
		struct kbase_jd_atom *katom)
{
	struct kbase_gpu_work *gw = &kbdev->gpu_work;
	struct kbase_gpu_work_uid *u = katom->kctx->work_uid;
	unsigned long flags;
	u64 now;

	/* Protected work is not reported */
	if (!u || katom->gpu_work_running || kbase_jd_katom_is_protected(katom))
		return;

	spin_lock_irqsave(&gw->lock, flags);
	now = ktime_get_raw_ns();
	kbase_gpu_work_roll(u, now);
	if (!u->nr_running++) {
		u->active_since = now;
		if (!u->period_start) {
			u->period_start = now;
			u->active_ns = 0;
			if (trace_gpu_work_period_enabled())
				schedule_delayed_work(&gw->work,
					msecs_to_jiffies(KBASE_GPU_WORK_FLUSH_MS));
		}
	}
	katom->gpu_work_running = true;
	spin_unlock_irqrestore(&gw->lock, flags);
}

void kbase_gpu_work_period_atom_stop(struct kbase_device *kbdev,
		struct kbase_jd_atom *katom)
{
	struct kbase_gpu_work *gw = &kbdev->gpu_work;
	struct kbase_gpu_work_uid *u = katom->kctx->work_uid;
	unsigned long flags;
	u64 now;

	if (!katom->gpu_work_running)
		return;

	spin_lock_irqsave(&gw->lock, flags);
	katom->gpu_work_running = false;
	if (!u) {
		spin_unlock_irqrestore(&gw->lock, flags);
		return;
	}
	now = ktime_get_raw_ns();
	kbase_gpu_work_roll(u, now);
	if (!WARN_ON(!u->nr_running) && !--u->nr_running)
		u->active_ns += now - u->active_since;
	spin_unlock_irqrestore(&gw->lock, flags);
}
