/* SPDX-License-Identifier: GPL-2.0 */
#define pr_fmt(fmt) "silead_fp: " fmt

#include "silead.h"

#include <asm/unaligned.h>
#include <linux/delay.h>
#include <linux/uaccess.h>

/* GSL6157B partial (32x32) and full (36x160) capture window register tables */
static const struct sil_reg_pair sil_reg_partial[] = {
	{ 0xff080054, 0x00000100 },
	{ 0xff080150, 0x00610007 },
	{ 0xff080154, 0x00410000 },
	{ 0xff080188, 0x08004000 },
	{ 0xff080110, 0x04100302 },
	{ 0xff080164, 0x00000000 },
	{ 0xff080168, 0x00000000 },
	{ 0xff08016c, 0x00000000 },
	{ 0xff080130, 0x00000201 },
	{ 0xff080000, 0x20226040 },
};

static const struct sil_reg_pair sil_reg_full[] = {
	{ 0xff080054, 0x000005a0 },
	{ 0xff080150, 0x009f0008 },
	{ 0xff080154, 0x00000000 },
	{ 0xff080188, 0x0001f000 },
	{ 0xff080110, 0x9f010009 },
	{ 0xff080164, 0xffffffff },
	{ 0xff080168, 0xffffffff },
	{ 0xff08016c, 0xffffffff },
	{ 0xff080130, 0x00000101 },
	{ 0xff080000, 0x20227040 },
};

static int silead_read_partial_frame(struct silead_ctx *s, union fp_spi_ctrl ctrl, u8 *out)
{
	static const u8 rd[2] = { 0x00, 0x00 };
	u32 chunk = clamp(sil_rd_chunk, 1, SIL_FW_RX_MAX);
	u32 off, n;
	int r;

	r = silead_spi_tx(ctrl, (u8 *)rd, 2);
	if (r) {
		silead_inval_cache(s);
		return r;
	}
	s->first_read = false;

	for (off = 0; off < SIL_PARTIAL_LEN; off += n) {
		n = min(chunk, SIL_PARTIAL_LEN - off);
		r = mcu_spi_rw(SIL_SPI_BUS, ctrl, (u8 *)rd, 2, out + off, n);
		if (r) {
			silead_inval_cache(s);
			return -EIO;
		}
	}
	return 0;
}

static int silead_read_full_frame(struct silead_ctx *s, union fp_spi_ctrl ctrl, u8 *out)
{
	static const u8 rd[2] = { 0x00, 0x00 };
	u32 row, k, col;
	int r;

	s->fw_n = clamp(sil_frame_rows_per_xfer, 1, SIL_FW_MAX_ROWS);
	s->fw_nrows = 0;
	s->fw_ipc = 0;
	s->fw_t0 = ktime_get();

	r = silead_spi_tx(ctrl, (u8 *)rd, 2);
	if (r) {
		silead_inval_cache(s);
		return r;
	}
	s->first_read = false;

	for (row = 0; row < SIL_FRAME_ROWS; row += s->fw_nrows) {
		r = silead_frame_fetch(s, ctrl, row);
		if (r)
			return r;
		for (k = 0; k < s->fw_nrows; k++) {
			u8 *dst = out + (row + k) * SIL_FRAME_OUT_W;

			for (col = 0; col < SIL_FRAME_OUT_W; col++)
				dst[col] = silead_frame_pixel(s, k, col);
		}
	}

	s->fw_state = SIL_FW_IDLE;
	if (sil_frame_stats)
		pr_info_ratelimited("%s: frame %lld us, %u ipc, %u rows/xfer\n",
				    __func__,
				    ktime_us_delta(ktime_get(), s->fw_t0),
				    s->fw_ipc, s->fw_n);
	return 0;
}

static int silead_poll_bf_ready(struct silead_ctx *s, union fp_spi_ctrl ctrl,
				u32 poll_us, u32 timeout_ms)
{
	static const u8 bf_cmd[2] = { 0xbf, 0x00 };
	unsigned long poll_min = poll_us - 200;
	ktime_t deadline = ktime_add_ms(ktime_get(), timeout_ms);
	u8 bf_rx[4];

	for (;;) {
		usleep_range(poll_min, poll_us);
		if (mcu_spi_rw(SIL_SPI_BUS, ctrl, (u8 *)bf_cmd, 2, bf_rx, sizeof(bf_rx))) {
			silead_inval_cache(s);
			return -EIO;
		}
		if (get_unaligned_le32(bf_rx))
			return 0;
		if (ktime_after(ktime_get(), deadline))
			return -ETIMEDOUT;
	}
}

/* Caller holds s->lock */
long silead_exec_regs(struct fp_data *fp, void __user *argp)
{
	struct silead_ctx *s = fp->silead;
	struct sil_exec_regs req;
	union fp_spi_ctrl ctrl;
	u32 i;
	int r = 0;

	BUILD_BUG_ON(sizeof(struct sil_reg_pair) != 8);
	BUILD_BUG_ON(sizeof(struct sil_exec_regs) != 264);

	if (!s || !s->inited)
		return -ENODEV;
	if (copy_from_user(&req, argp, sizeof(req)))
		return -EFAULT;
	if (req.count > SIL_EXEC_MAX_REGS)
		return -EINVAL;
	if (!req.count)
		return 0;

	if (req.flags & SIL_EXEC_F_INVAL_PAGE)
		s->cur_page = SIL_PAGE_INVALID;

	ctrl = silead_spi_ctrl(fp);
	silead_vote_acquire(s);
	for (i = 0; i < req.count; i++) {
		r = silead_write_reg(s, ctrl, req.regs[i].addr, req.regs[i].val);
		if (r)
			break;
	}
	silead_vote_release(s);
	return r;
}

long silead_capture_frame(struct fp_data *fp, void __user *argp)
{
	struct silead_ctx *s = fp->silead;
	struct sil_capture_frame req;
	const struct sil_reg_pair *mode_tbl;
	size_t mode_len, i;
	union fp_spi_ctrl ctrl;
	u8 __user *ubuf;
	u32 need_len, poll_us, timeout_ms;
	int r = 0;

	BUILD_BUG_ON(sizeof(struct sil_capture_frame) != 40);

	if (!s || !s->cap_buf)
		return -ENODEV;
	if (copy_from_user(&req, argp, sizeof(req)))
		return -EFAULT;

	if (req.mode == SIL_CAP_MODE_PARTIAL) {
		need_len = SIL_PARTIAL_LEN;
		mode_tbl = sil_reg_partial;
		mode_len = ARRAY_SIZE(sil_reg_partial);
	} else if (req.mode == SIL_CAP_MODE_FULL) {
		need_len = SIL_FRAME_OUT_LEN;
		mode_tbl = sil_reg_full;
		mode_len = ARRAY_SIZE(sil_reg_full);
	} else {
		return -EINVAL;
	}
	if (!req.buf_ptr || req.buf_len < need_len)
		return -EINVAL;

	ubuf = u64_to_user_ptr(req.buf_ptr);
	poll_us = req.poll_us ? clamp_t(u32, req.poll_us, 250, 50000) : 1500;
	timeout_ms = req.timeout_ms ? clamp_t(u32, req.timeout_ms, 10, 5000) : 500;

	req.out_status = SIL_CAP_STATUS_SPI_ERR;

	mutex_lock(&s->lock);
	if (!s->inited) {
		mutex_unlock(&s->lock);
		return -ENODEV;
	}

	ctrl = silead_spi_ctrl(fp);
	silead_vote_acquire(s);

	/* Write 0xff000020 before 0xff08000c so the active page matches mode_tbl[0] and 0xff080024. */
	if ((req.flags & SIL_CAP_F_SET_GAIN) || req.gain_v20) {
		r = silead_write_reg(s, ctrl, 0xff000020, req.gain_v20);
		if (r)
			goto out_vote;
	}
	if ((req.flags & SIL_CAP_F_SET_GAIN) || req.gain_v0c) {
		r = silead_write_reg(s, ctrl, 0xff08000c, req.gain_v0c);
		if (r)
			goto out_vote;
	}

	if ((req.flags & SIL_CAP_F_FORCE_MODE) || s->mode_cur != (int)req.mode) {
		for (i = 0; i < mode_len; i++) {
			r = silead_write_reg(s, ctrl, mode_tbl[i].addr, mode_tbl[i].val);
			if (r)
				goto out_vote;
		}
		s->mode_cur = (int)req.mode;
		s->win = (req.mode == SIL_CAP_MODE_PARTIAL) ? SIL_WIN_PARTIAL : SIL_WIN_FULL;
	}

	r = silead_write_reg(s, ctrl, 0xbf, 0);
	if (r)
		goto out_vote;
	r = silead_write_reg(s, ctrl, 0xff080024, 0);
	if (r)
		goto out_vote;

	r = silead_poll_bf_ready(s, ctrl, poll_us, timeout_ms);
	if (r) {
		if (r == -ETIMEDOUT) {
			silead_inval_cache(s);
			req.out_status = SIL_CAP_STATUS_TIMEOUT;
		}
		goto out_vote;
	}

	/* Reset sensor FIFO read pointer to page 0 before streaming frame data. */
	r = silead_set_page(s, ctrl, 0, true);
	if (r)
		goto out_vote;

	if (req.mode == SIL_CAP_MODE_PARTIAL)
		r = silead_read_partial_frame(s, ctrl, s->cap_buf);
	else
		r = silead_read_full_frame(s, ctrl, s->cap_buf);

	if (!r)
		req.out_status = SIL_CAP_STATUS_OK;

out_vote:
	silead_vote_release(s);
	if (!r && copy_to_user(ubuf, s->cap_buf, need_len))
		r = -EFAULT;
	mutex_unlock(&s->lock);

	if (put_user(req.out_status,
		     &((struct sil_capture_frame __user *)argp)->out_status) &&
	    !r)
		r = -EFAULT;
	return r;
}
