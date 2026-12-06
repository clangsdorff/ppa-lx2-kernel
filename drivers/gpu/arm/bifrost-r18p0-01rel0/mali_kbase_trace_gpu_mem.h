/* SPDX-License-Identifier: GPL-2.0 */
/*
 * GPU memory reporting through the gpu_mem/gpu_mem_total tracepoint
 */

#ifndef _KBASE_TRACE_GPU_MEM_H_
#define _KBASE_TRACE_GPU_MEM_H_

#include <linux/types.h>

struct kbase_device;
struct kbase_context;
struct kbase_process;
struct dma_buf;

/* The GPU id reported in the tracepoint, there is a single GPU */
#define KBASE_GPU_MEM_GPU_ID 0

void kbase_gpu_mem_init(struct kbase_device *kbdev);
void kbase_gpu_mem_term(struct kbase_device *kbdev);

/* Attach the context to the accounting of its process */
int kbase_gpu_mem_ctx_init(struct kbase_context *kctx);
void kbase_gpu_mem_ctx_term(struct kbase_context *kctx);

/*
 * Account pages that became or stopped being backed on the GPU. @kctx is NULL
 * for device-wide pages such as the MMU tables of the address space 0.
 */
void kbase_gpu_mem_pages_inc(struct kbase_device *kbdev,
		struct kbase_context *kctx, size_t pages);
void kbase_gpu_mem_pages_dec(struct kbase_device *kbdev,
		struct kbase_context *kctx, size_t pages);

/*
 * Account an imported dma-buf once per process and once per device. The
 * returned process holds the accounting and must be given back to
 * kbase_gpu_mem_dma_buf_del(), as the dma-buf can outlive the context. NULL
 * means nothing was accounted.
 */
struct kbase_process *kbase_gpu_mem_dma_buf_add(struct kbase_context *kctx,
		struct dma_buf *dma_buf, size_t pages);
/* Drop the accounting of *@kprcs and clear it, does nothing for NULL */
void kbase_gpu_mem_dma_buf_del(struct kbase_process **kprcs,
		struct dma_buf *dma_buf);

#endif /* _KBASE_TRACE_GPU_MEM_H_ */
