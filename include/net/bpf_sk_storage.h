/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (c) 2019 Facebook */
#ifndef _BPF_SK_STORAGE_H
#define _BPF_SK_STORAGE_H

struct sock;

#ifdef CONFIG_BPF_SYSCALL
void bpf_sk_storage_free(struct sock *sk);
int bpf_sk_storage_clone(const struct sock *sk, struct sock *newsk);

extern const struct bpf_func_proto bpf_sk_storage_get_proto;
extern const struct bpf_func_proto bpf_sk_storage_get_cg_sock_proto;
#else
static inline void bpf_sk_storage_free(struct sock *sk)
{
}

static inline int bpf_sk_storage_clone(const struct sock *sk,
				       struct sock *newsk)
{
	return 0;
}
#endif

#endif /* _BPF_SK_STORAGE_H */
