/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Per UID GPU active time, reported through power/gpu_work_period
 */

#ifndef _KBASE_GPU_WORK_PERIOD_H_
#define _KBASE_GPU_WORK_PERIOD_H_

struct kbase_device;
struct kbase_context;
struct kbase_jd_atom;

#ifdef CONFIG_MALI_GPU_WORK_PERIOD

void kbase_gpu_work_period_init(struct kbase_device *kbdev);
void kbase_gpu_work_period_term(struct kbase_device *kbdev);

/* Attach the context to the accounting of its UID */
int kbase_gpu_work_period_ctx_init(struct kbase_context *kctx);
void kbase_gpu_work_period_ctx_term(struct kbase_context *kctx);

/*
 * The atom started or stopped executing on the GPU. Called with the HW access
 * lock held. Stop is a no-op for an atom that was not started.
 */
void kbase_gpu_work_period_atom_start(struct kbase_device *kbdev,
		struct kbase_jd_atom *katom);
void kbase_gpu_work_period_atom_stop(struct kbase_device *kbdev,
		struct kbase_jd_atom *katom);

#else

static inline void kbase_gpu_work_period_init(struct kbase_device *kbdev)
{
}

static inline void kbase_gpu_work_period_term(struct kbase_device *kbdev)
{
}

static inline int kbase_gpu_work_period_ctx_init(struct kbase_context *kctx)
{
	return 0;
}

static inline void kbase_gpu_work_period_ctx_term(struct kbase_context *kctx)
{
}

static inline void kbase_gpu_work_period_atom_start(struct kbase_device *kbdev,
		struct kbase_jd_atom *katom)
{
}

static inline void kbase_gpu_work_period_atom_stop(struct kbase_device *kbdev,
		struct kbase_jd_atom *katom)
{
}

#endif /* CONFIG_MALI_GPU_WORK_PERIOD */

#endif /* _KBASE_GPU_WORK_PERIOD_H_ */
