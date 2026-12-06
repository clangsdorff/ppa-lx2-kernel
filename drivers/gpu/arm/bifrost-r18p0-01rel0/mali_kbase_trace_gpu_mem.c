// SPDX-License-Identifier: GPL-2.0
/*
 * GPU memory reporting through the gpu_mem/gpu_mem_total tracepoint
 *
 * The totals are kept under one lock and the tracepoints are emitted before
 * it is dropped, so the values reach the consumer in the order they were set.
 */

#include <linux/rbtree.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <trace/events/gpu_mem.h>

#include <mali_kbase.h>
#include "mali_kbase_trace_gpu_mem.h"

static void kbase_gpu_mem_emit(struct kbase_device *kbdev,
		struct kbase_process *kprcs)
{
	trace_gpu_mem_total(KBASE_GPU_MEM_GPU_ID, 0,
			(u64)kbdev->memdev.total_gpu_pages << PAGE_SHIFT);
	if (kprcs && !kprcs->dead)
		trace_gpu_mem_total(KBASE_GPU_MEM_GPU_ID, kprcs->tgid,
				(u64)kprcs->total_gpu_pages << PAGE_SHIFT);
}

static void kbase_gpu_mem_sub(size_t *total, size_t pages)
{
	if (WARN_ON_ONCE(pages > *total))
		*total = 0;
	else
		*total -= pages;
}

void kbase_gpu_mem_init(struct kbase_device *kbdev)
{
	struct kbasep_mem_device *memdev = &kbdev->memdev;

	spin_lock_init(&memdev->gpu_mem_lock);
	memdev->total_gpu_pages = 0;
	memdev->process_root = RB_ROOT;
	memdev->dma_buf_root = RB_ROOT;
}

void kbase_gpu_mem_term(struct kbase_device *kbdev)
{
	struct kbasep_mem_device *memdev = &kbdev->memdev;

	WARN_ON(!RB_EMPTY_ROOT(&memdev->process_root));
	WARN_ON(!RB_EMPTY_ROOT(&memdev->dma_buf_root));
}

static struct kbase_process *kbase_process_find(struct rb_root *root,
		pid_t tgid, struct rb_node ***link, struct rb_node **parent)
{
	struct rb_node **new = &root->rb_node;
	struct rb_node *prev = NULL;

	while (*new) {
		struct kbase_process *kprcs =
			rb_entry(*new, struct kbase_process, node);

		prev = *new;
		if (tgid < kprcs->tgid)
			new = &(*new)->rb_left;
		else if (tgid > kprcs->tgid)
			new = &(*new)->rb_right;
		else
			return kprcs;
	}

	*link = new;
	*parent = prev;
	return NULL;
}

int kbase_gpu_mem_ctx_init(struct kbase_context *kctx)
{
	struct kbasep_mem_device *memdev = &kctx->kbdev->memdev;
	struct kbase_process *kprcs, *spare;
	struct rb_node **link = NULL;
	struct rb_node *parent = NULL;
	unsigned long flags;

	spare = kzalloc(sizeof(*spare), GFP_KERNEL);
	if (!spare)
		return -ENOMEM;

	spin_lock_irqsave(&memdev->gpu_mem_lock, flags);
	kprcs = kbase_process_find(&memdev->process_root, kctx->tgid,
			&link, &parent);
	if (!kprcs) {
		kprcs = spare;
		spare = NULL;
		kprcs->kbdev = kctx->kbdev;
		kprcs->tgid = kctx->tgid;
		kprcs->dma_buf_root = RB_ROOT;
		rb_link_node(&kprcs->node, parent, link);
		rb_insert_color(&kprcs->node, &memdev->process_root);
	}
	kprcs->refs++;
	kprcs->kctx_count++;
	kctx->kprcs = kprcs;
	spin_unlock_irqrestore(&memdev->gpu_mem_lock, flags);

	kfree(spare);
	return 0;
}

/* Called with the lock held, returns true when @kprcs must be freed */
static bool kbase_process_put(struct kbase_process *kprcs)
{
	return --kprcs->refs == 0;
}

static void kbase_process_free(struct kbase_process *kprcs)
{
	struct kbase_dma_buf_node *buf, *tmp;

	WARN_ON(kprcs->total_gpu_pages);
	WARN_ON(!RB_EMPTY_ROOT(&kprcs->dma_buf_root));
	rbtree_postorder_for_each_entry_safe(buf, tmp, &kprcs->dma_buf_root,
			node)
		kfree(buf);
	kfree(kprcs);
}

void kbase_gpu_mem_ctx_term(struct kbase_context *kctx)
{
	struct kbasep_mem_device *memdev = &kctx->kbdev->memdev;
	struct kbase_process *kprcs = kctx->kprcs;
	unsigned long flags;
	bool release;

	if (!kprcs)
		return;

	spin_lock_irqsave(&memdev->gpu_mem_lock, flags);
	kctx->kprcs = NULL;
	if (!--kprcs->kctx_count) {
		rb_erase(&kprcs->node, &memdev->process_root);
		kprcs->dead = true;
		/* A size of 0 makes the consumers drop the process */
		trace_gpu_mem_total(KBASE_GPU_MEM_GPU_ID, kprcs->tgid, 0);
	}
	release = kbase_process_put(kprcs);
	spin_unlock_irqrestore(&memdev->gpu_mem_lock, flags);

	if (release)
		kbase_process_free(kprcs);
}

void kbase_gpu_mem_pages_inc(struct kbase_device *kbdev,
		struct kbase_context *kctx, size_t pages)
{
	struct kbasep_mem_device *memdev = &kbdev->memdev;
	struct kbase_process *kprcs;
	unsigned long flags;

	if (!pages)
		return;

	spin_lock_irqsave(&memdev->gpu_mem_lock, flags);
	kprcs = kctx ? kctx->kprcs : NULL;
	memdev->total_gpu_pages += pages;
	if (kprcs)
		kprcs->total_gpu_pages += pages;
	kbase_gpu_mem_emit(kbdev, kprcs);
	spin_unlock_irqrestore(&memdev->gpu_mem_lock, flags);
}

void kbase_gpu_mem_pages_dec(struct kbase_device *kbdev,
		struct kbase_context *kctx, size_t pages)
{
	struct kbasep_mem_device *memdev = &kbdev->memdev;
	struct kbase_process *kprcs;
	unsigned long flags;

	if (!pages)
		return;

	spin_lock_irqsave(&memdev->gpu_mem_lock, flags);
	kprcs = kctx ? kctx->kprcs : NULL;
	kbase_gpu_mem_sub(&memdev->total_gpu_pages, pages);
	if (kprcs)
		kbase_gpu_mem_sub(&kprcs->total_gpu_pages, pages);
	kbase_gpu_mem_emit(kbdev, kprcs);
	spin_unlock_irqrestore(&memdev->gpu_mem_lock, flags);
}

/*
 * Take a reference on @dma_buf in @root. Returns true if this is the first
 * reference, in which case @spare is consumed.
 */
static bool kbase_dma_buf_node_get(struct rb_root *root,
		struct dma_buf *dma_buf, size_t pages,
		struct kbase_dma_buf_node **spare)
{
	struct rb_node **new = &root->rb_node;
	struct rb_node *parent = NULL;
	struct kbase_dma_buf_node *buf;

	while (*new) {
		buf = rb_entry(*new, struct kbase_dma_buf_node, node);

		parent = *new;
		if (dma_buf < buf->dma_buf) {
			new = &(*new)->rb_left;
		} else if (dma_buf > buf->dma_buf) {
			new = &(*new)->rb_right;
		} else {
			buf->count++;
			return false;
		}
	}

	/* No node could be allocated, the matching put finds nothing */
	if (!*spare)
		return false;

	buf = *spare;
	*spare = NULL;
	buf->dma_buf = dma_buf;
	buf->pages = pages;
	buf->count = 1;
	rb_link_node(&buf->node, parent, new);
	rb_insert_color(&buf->node, root);
	return true;
}

/*
 * Drop a reference on @dma_buf in @root. Returns the node if this was the last
 * reference, the caller then frees it and releases node->pages.
 */
static struct kbase_dma_buf_node *kbase_dma_buf_node_put(struct rb_root *root,
		struct dma_buf *dma_buf)
{
	struct rb_node *n = root->rb_node;

	while (n) {
		struct kbase_dma_buf_node *buf =
			rb_entry(n, struct kbase_dma_buf_node, node);

		if (dma_buf < buf->dma_buf) {
			n = n->rb_left;
		} else if (dma_buf > buf->dma_buf) {
			n = n->rb_right;
		} else {
			if (--buf->count)
				return NULL;
			rb_erase(&buf->node, root);
			return buf;
		}
	}

	return NULL;
}

struct kbase_process *kbase_gpu_mem_dma_buf_add(struct kbase_context *kctx,
		struct dma_buf *dma_buf, size_t pages)
{
	struct kbase_device *kbdev = kctx->kbdev;
	struct kbasep_mem_device *memdev = &kbdev->memdev;
	struct kbase_dma_buf_node *dev_spare, *prcs_spare;
	struct kbase_process *kprcs;
	unsigned long flags;

	if (!pages)
		return NULL;

	dev_spare = kzalloc(sizeof(*dev_spare), GFP_KERNEL);
	prcs_spare = kzalloc(sizeof(*prcs_spare), GFP_KERNEL);

	spin_lock_irqsave(&memdev->gpu_mem_lock, flags);
	kprcs = kctx->kprcs;
	if (kbase_dma_buf_node_get(&memdev->dma_buf_root, dma_buf, pages,
			&dev_spare))
		memdev->total_gpu_pages += pages;
	if (kprcs) {
		if (kbase_dma_buf_node_get(&kprcs->dma_buf_root, dma_buf,
				pages, &prcs_spare))
			kprcs->total_gpu_pages += pages;
		kprcs->refs++;
	}
	kbase_gpu_mem_emit(kbdev, kprcs);
	spin_unlock_irqrestore(&memdev->gpu_mem_lock, flags);

	kfree(dev_spare);
	kfree(prcs_spare);
	return kprcs;
}

void kbase_gpu_mem_dma_buf_del(struct kbase_process **owner,
		struct dma_buf *dma_buf)
{
	struct kbase_process *kprcs = *owner;
	struct kbasep_mem_device *memdev;
	struct kbase_dma_buf_node *dev_buf, *prcs_buf;
	unsigned long flags;
	bool release;

	if (!kprcs)
		return;
	*owner = NULL;

	memdev = &kprcs->kbdev->memdev;

	spin_lock_irqsave(&memdev->gpu_mem_lock, flags);
	dev_buf = kbase_dma_buf_node_put(&memdev->dma_buf_root, dma_buf);
	if (dev_buf)
		kbase_gpu_mem_sub(&memdev->total_gpu_pages, dev_buf->pages);
	prcs_buf = kbase_dma_buf_node_put(&kprcs->dma_buf_root, dma_buf);
	if (prcs_buf)
		kbase_gpu_mem_sub(&kprcs->total_gpu_pages, prcs_buf->pages);
	kbase_gpu_mem_emit(kprcs->kbdev, kprcs);
	release = kbase_process_put(kprcs);
	spin_unlock_irqrestore(&memdev->gpu_mem_lock, flags);

	kfree(dev_buf);
	kfree(prcs_buf);
	if (release)
		kbase_process_free(kprcs);
}
