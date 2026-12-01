/* SPDX-License-Identifier: GPL-2.0 */
#ifndef LINUX_SILEAD_INTERNAL_H
#define LINUX_SILEAD_INTERNAL_H

#include "fingerprint.h"
#include "silead_uapi.h"

#include <linux/atomic.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/mutex.h>
#include <linux/pm_wakeup.h>
#include <linux/poll.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/wait.h>

union fp_spi_ctrl {
	u32 data;
	struct {
		u32 gpio_cs : 16;
		u32 baudrate : 5;
		u32 mode : 2;
		u32 bits_per_word : 5;
		u32 rsv_28_31 : 4;
	} b;
};

extern int mcu_spi_rw(u8 bus_num, union fp_spi_ctrl ctrl, u8 *tx,
		      u32 tx_len, u8 *rx_out, u32 rx_len);

#define SIL_MSG_IRQ		1
#define SIL_MSG_DISCONNECT	5
#define SIL_MSG_QLEN		16

#define SIL_SPI_BUS		2
#define SIL_SPI_MAX_XFER	2048
#define SIL_SPI_MAX_WR		120
#define SIL_SPI_MAX_MSGS	16

/* WAKELOCK(0) arms a grace timer so the AP stays awake while userspace hands off wake */
#define SIL_WS_IRQ_MS		1000
#define SIL_WS_GRACE_MS		500

#define SIL_FRAME_SRC_W		32
#define SIL_FRAME_OUT_W		36
#define SIL_FRAME_ROWS		160
#define SIL_FW_BUF_LEN		128
/* IOMCU silently zero-fills past 84 B on one SPI read */
#define SIL_FW_RX_MAX		84
#define SIL_FW_MAX_ROWS		(((SIL_FW_RX_MAX - SIL_FRAME_SRC_W) / SIL_FRAME_OUT_W) + 1)
#define SIL_FRAME_OUT_LEN	(SIL_FRAME_OUT_W * SIL_FRAME_ROWS)
#define SIL_PARTIAL_LEN		1024

#define SIL_REG_PAGE		0xf0
#define SIL_WIN_PAGE		(0xff080150 >> 7)
#define SIL_WIN_REG		(0xff080150 & 0x7f)
#define SIL_WIN_W36		8
#define SIL_WIN_PARTIAL		0x00610007
#define SIL_WIN_FULL		0x009f0008
#define SIL_PAGE_INVALID	U32_MAX

#define SIL_MODE_UNKNOWN	(-1)

enum sil_fw_state {
	SIL_FW_IDLE = 0,
	SIL_FW_ARMED,
	SIL_FW_ACTIVE,
};

struct silead_ctx {
	struct mutex lock;
	struct wakeup_source ws;

	spinlock_t q_lock;
	wait_queue_head_t wq;
	u8 q[SIL_MSG_QLEN];
	unsigned int q_head;
	unsigned int q_cnt;

	bool inited;
	unsigned int vote_cnt;
	struct file *owner;

	bool first_read;
	u8 spi_mode;
	u8 spi_bits;
	u8 spi_lsb;
	u32 spi_speed;
	u32 spi_mode32;
	u8 dbg_level;

	u32 page;
	u32 cur_page;
	u32 win;
	int mode_cur;

	atomic_t irq_pending;
	atomic_t wait_cancel;

	enum sil_fw_state fw_state;
	u32 fw_off;
	u32 fw_row0;
	u32 fw_nrows;
	u32 fw_n;
	u32 fw_ipc;
	ktime_t fw_t0;
	u8 fw_buf[SIL_FW_BUF_LEN];

	u8 *cap_buf;
};

/* Module parameters exposed under /sys/module/fingerprint/parameters/ */
extern int sil_spi_mhz;
extern int sil_rd_chunk;
extern int sil_hdr3_prime;
extern int sil_frame_w36;
extern int sil_frame_rows_per_xfer;
extern int sil_frame_stats;

/* silead_spi.c */
void silead_vote_acquire(struct silead_ctx *s);
void silead_vote_release(struct silead_ctx *s);
void silead_inval_cache(struct silead_ctx *s);
union fp_spi_ctrl silead_spi_ctrl(struct fp_data *fp);
int silead_spi_tx(union fp_spi_ctrl ctrl, u8 *tx, u32 len);
int silead_set_page(struct silead_ctx *s, union fp_spi_ctrl ctrl, u32 page, bool force);
int silead_write_reg(struct silead_ctx *s, union fp_spi_ctrl ctrl, u32 addr, u32 val);
int silead_frame_fetch(struct silead_ctx *s, union fp_spi_ctrl ctrl, u32 row);
u8 silead_frame_pixel(const struct silead_ctx *s, u32 k, u32 col);
long silead_spi_ioctl(struct fp_data *fp, unsigned int cmd, void __user *argp);

/* silead_capture.c */
long silead_exec_regs(struct fp_data *fp, void __user *argp);
long silead_capture_frame(struct fp_data *fp, void __user *argp);

/* silead_bridge.c */
int silead_probe(struct fp_data *fp);
void silead_remove(struct fp_data *fp);
void silead_on_irq(struct fp_data *fp);
ssize_t silead_read(struct file *file, char __user *buff, size_t count);
unsigned int silead_poll(struct file *file, poll_table *wait);
void silead_release(struct fp_data *fp, struct file *file);
long silead_ioctl(struct file *file, struct fp_data *fp, unsigned int cmd,
		  void __user *argp);

#endif
