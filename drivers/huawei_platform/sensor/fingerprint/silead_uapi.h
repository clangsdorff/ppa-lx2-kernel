/* SPDX-License-Identifier: GPL-2.0 */
#ifndef LINUX_SILEAD_UAPI_H
#define LINUX_SILEAD_UAPI_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define SIFP_IOC_MAGIC		's'
#define SIL_DEVNAME_LEN		16

struct fp_dev_key_t {
	__s32 key;
	__u32 value;
};

struct fp_dev_conf_t {
	__u8 mode;
	__u8 bits;
	__u16 delay;
	__u32 speed;
	char dev[SIL_DEVNAME_LEN];
	__u8 nl_id;
	__u8 dev_id;
	__u16 reserve;
	__u32 reg;
	char ta[SIL_DEVNAME_LEN];
};

#define SIFP_IOC_RESET		_IOW(SIFP_IOC_MAGIC, 10, __u8)
#define SIFP_IOC_ENABLE_IRQ	_IO(SIFP_IOC_MAGIC, 11)
#define SIFP_IOC_DISABLE_IRQ	_IO(SIFP_IOC_MAGIC, 12)
#define SIFP_IOC_WAIT_IRQ	_IOR(SIFP_IOC_MAGIC, 13, __u8)
#define SIFP_IOC_CLR_IRQ	_IO(SIFP_IOC_MAGIC, 14)
#define SIFP_IOC_KEY_EVENT	_IOW(SIFP_IOC_MAGIC, 15, struct fp_dev_key_t)
#define SIFP_IOC_INIT		_IOR(SIFP_IOC_MAGIC, 16, struct fp_dev_conf_t)
#define SIFP_IOC_DEINIT		_IO(SIFP_IOC_MAGIC, 17)
#define SIFP_IOC_IRQ_STATUS	_IOR(SIFP_IOC_MAGIC, 18, __u8)
#define SIFP_IOC_SCR_STATUS	_IOR(SIFP_IOC_MAGIC, 20, __u8)
#define SIFP_IOC_GET_VER	_IOR(SIFP_IOC_MAGIC, 21, char[10])
#define SIFP_IOC_SET_KMAP	_IOW(SIFP_IOC_MAGIC, 22, __u16[7])
#define SIFP_IOC_ACQ_SPI	_IO(SIFP_IOC_MAGIC, 23)
#define SIFP_IOC_RLS_SPI	_IO(SIFP_IOC_MAGIC, 24)
#define SIFP_IOC_PKG_SIZE	_IOR(SIFP_IOC_MAGIC, 25, __u8)
#define SIFP_IOC_DBG_LEVEL	_IOWR(SIFP_IOC_MAGIC, 26, __u8)
#define SIFP_IOC_WAKELOCK	_IOW(SIFP_IOC_MAGIC, 27, __u8)
#define SIFP_IOC_PWDN		_IOW(SIFP_IOC_MAGIC, 28, __u8)
#define SIFP_IOC_PROC_NODE	_IOW(SIFP_IOC_MAGIC, 29, char[32])

#define SIL_EXEC_MAX_REGS	32
#define SIL_EXEC_F_INVAL_PAGE	(1U << 0)

struct sil_reg_pair {
	__u32 addr;
	__u32 val;
};

struct sil_exec_regs {
	__u32 count;
	__u32 flags;
	struct sil_reg_pair regs[SIL_EXEC_MAX_REGS];
};

#define SIL_CAP_MODE_PARTIAL	0
#define SIL_CAP_MODE_FULL	1

#define SIL_CAP_F_SET_GAIN	(1U << 0)
#define SIL_CAP_F_FORCE_MODE	(1U << 1)

#define SIL_CAP_STATUS_OK	0
#define SIL_CAP_STATUS_TIMEOUT	1
#define SIL_CAP_STATUS_SPI_ERR	2

struct sil_capture_frame {
	__u32 mode;
	__u32 gain_v0c;
	__u32 gain_v20;
	__u32 poll_us;
	__u32 timeout_ms;
	__u32 flags;
	__u64 buf_ptr;
	__u32 buf_len;
	__u32 out_status;
};

#define SIL_WAIT_EVENT_TIMEOUT	0
#define SIL_WAIT_EVENT_IRQ	1
#define SIL_WAIT_EVENT_CANCEL	2

#define SIL_WAIT_F_CLEAR_IRQ	(1U << 0)
#define SIL_WAIT_F_CLEAR_CANCEL	(1U << 1)

struct sil_wait_irq_arg {
	__u32 timeout_ms;
	__u32 flags;
	__u32 out_event;
	__u32 reserved;
};

#define SIL_IOC_EXEC_REGS	_IOW(SIFP_IOC_MAGIC, 40, struct sil_exec_regs)
#define SIL_IOC_CAPTURE_FRAME	_IOWR(SIFP_IOC_MAGIC, 41, struct sil_capture_frame)
#define SIL_IOC_WAIT_IRQ	_IOWR(SIFP_IOC_MAGIC, 42, struct sil_wait_irq_arg)
#define SIL_IOC_CANCEL_WAIT	_IO(SIFP_IOC_MAGIC, 43)

#endif
