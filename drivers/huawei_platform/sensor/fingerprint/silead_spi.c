/* SPDX-License-Identifier: GPL-2.0 */
#define pr_fmt(fmt) "silead_fp: " fmt

#include "silead.h"

#include <asm/unaligned.h>
#include <linux/compat.h>
#include <linux/gpio.h>
#include <linux/hisi/hisi_idle_sleep.h>
#include <linux/moduleparam.h>
#include <linux/slab.h>
#include <linux/spi/spidev.h>
#include <linux/uaccess.h>

int sil_spi_mhz = 10;
module_param(sil_spi_mhz, int, 0644);
int sil_rd_chunk = 84;
module_param(sil_rd_chunk, int, 0644);
int sil_hdr3_prime = 1;
module_param(sil_hdr3_prime, int, 0644);
int sil_frame_w36 = 1;
module_param(sil_frame_w36, int, 0644);
int sil_frame_rows_per_xfer = 2;
module_param(sil_frame_rows_per_xfer, int, 0644);
int sil_frame_stats;
module_param(sil_frame_stats, int, 0644);

void silead_vote_acquire(struct silead_ctx *s)
{
	if (s->vote_cnt++ == 0)
		hisi_idle_sleep_vote(ID_IOMCU, 1);
}

void silead_vote_release(struct silead_ctx *s)
{
	if (s->vote_cnt && --s->vote_cnt == 0)
		hisi_idle_sleep_vote(ID_IOMCU, 0);
}

void silead_inval_cache(struct silead_ctx *s)
{
	s->cur_page = SIL_PAGE_INVALID;
	s->mode_cur = SIL_MODE_UNKNOWN;
	s->first_read = false;
	s->fw_state = SIL_FW_IDLE;
}

union fp_spi_ctrl silead_spi_ctrl(struct fp_data *fp)
{
	union fp_spi_ctrl ctrl;

	ctrl.data = 0;
	ctrl.b.gpio_cs = (u16)(gpio_is_valid(fp->cs0_gpio) ? fp->cs0_gpio : 217);
	ctrl.b.baudrate = clamp(sil_spi_mhz, 0, 31);
	return ctrl;
}

int silead_spi_tx(union fp_spi_ctrl ctrl, u8 *tx, u32 len)
{
	/* Odd tx_len trips the IOMCU M7 SPI watchdog; reject before IPC. */
	if (len & 1) {
		pr_err("%s: odd tx_len %u rejected\n", __func__, len);
		return -EINVAL;
	}
	return mcu_spi_rw(SIL_SPI_BUS, ctrl, tx, len, NULL, 0) ? -EIO : 0;
}

int silead_set_page(struct silead_ctx *s, union fp_spi_ctrl ctrl, u32 page, bool force)
{
	u8 tx[6];
	int r;

	if (!force && s->cur_page == page)
		return 0;

	tx[0] = SIL_REG_PAGE;
	tx[1] = 0xff;
	put_unaligned_le32(page, tx + 2);
	r = silead_spi_tx(ctrl, tx, sizeof(tx));
	if (r) {
		silead_inval_cache(s);
		return r;
	}

	s->cur_page = page;
	s->page = page;
	s->first_read = true;
	return 0;
}

int silead_write_reg(struct silead_ctx *s, union fp_spi_ctrl ctrl, u32 addr, u32 val)
{
	u8 tx[6];
	u8 reg;
	int r;

	if (addr >= 0x80 && addr <= 0xff) {
		reg = (u8)addr;
	} else {
		r = silead_set_page(s, ctrl, addr >> 7, false);
		if (r)
			return r;
		reg = (u8)(addr & 0x7f);
	}

	tx[0] = reg;
	tx[1] = 0xff;
	put_unaligned_le32(val, tx + 2);
	r = silead_spi_tx(ctrl, tx, sizeof(tx));
	if (r) {
		silead_inval_cache(s);
		return r;
	}

	if (addr == SIL_REG_PAGE) {
		s->cur_page = val;
		s->page = val;
		s->first_read = true;
	} else if (addr == 0xff080150) {
		s->win = val;
		s->mode_cur = SIL_MODE_UNKNOWN;
	} else if (addr == 0xff080054 || addr == 0xff080000) {
		s->mode_cur = SIL_MODE_UNKNOWN;
	}
	return 0;
}

/*
 * Sensor row stride is 36 B. Each CS drops col 0 of the first row (junk) and
 * cols 32..35 of the last row, yielding (n - 1) * 36 + 32 bytes for n rows.
 * Multi-row reads borrow lost edge pixels from the adjacent row in the batch;
 * single-row reads repeat col 31 across cols 32..35.
 */
static int silead_frame_row_read(struct silead_ctx *s, union fp_spi_ctrl ctrl,
				 u32 row, u32 n)
{
	static const u8 rd[2] = { 0x00, 0x00 };
	u32 rx_len = (n - 1) * SIL_FRAME_OUT_W + SIL_FRAME_SRC_W;

	s->fw_ipc++;
	if (mcu_spi_rw(SIL_SPI_BUS, ctrl, (u8 *)rd, 2, s->fw_buf, rx_len)) {
		silead_inval_cache(s);
		return -EIO;
	}
	s->fw_row0 = row;
	s->fw_nrows = n;
	return 0;
}

int silead_frame_fetch(struct silead_ctx *s, union fp_spi_ctrl ctrl, u32 row)
{
	u32 n = min_t(u32, s->fw_n, SIL_FRAME_ROWS - row);
	int r;

	r = silead_frame_row_read(s, ctrl, row, n);
	if (!r || n == 1)
		return r;

	pr_warn_ratelimited("%s: %u row read failed at row %u, fallback to single rows\n",
			    __func__, n, row);
	s->fw_n = 1;
	return silead_frame_row_read(s, ctrl, row, 1);
}

u8 silead_frame_pixel(const struct silead_ctx *s, u32 k, u32 col)
{
	u32 max_col, idx;

	if (s->fw_nrows > 1 && k == 0 && col == 0) {
		idx = SIL_FRAME_OUT_W;
	} else if (s->fw_nrows > 1 && k + 1 == s->fw_nrows &&
		   col >= SIL_FRAME_SRC_W) {
		idx = (k - 1) * SIL_FRAME_OUT_W + col;
	} else {
		max_col = (k + 1 < s->fw_nrows) ?
			  (SIL_FRAME_OUT_W - 1) : (SIL_FRAME_SRC_W - 1);
		idx = k * SIL_FRAME_OUT_W + min(col, max_col);
	}
	return s->fw_buf[idx];
}

static int silead_frame_stream_read(struct silead_ctx *s, union fp_spi_ctrl ctrl,
				    u32 hdr, u32 len, u8 *rx)
{
	static const u8 rd[2] = { 0x00, 0x00 };
	u32 i, dlen = len - hdr;
	u8 *out = rx + hdr;
	int r;

	if (s->fw_state == SIL_FW_ARMED) {
		s->fw_state = SIL_FW_ACTIVE;
		s->fw_off = 0;
		s->fw_nrows = 0;
		s->fw_n = clamp(sil_frame_rows_per_xfer, 1, SIL_FW_MAX_ROWS);
		s->fw_ipc = 0;
		s->fw_t0 = ktime_get();
		if (hdr == 3) {
			r = silead_spi_tx(ctrl, (u8 *)rd, 2);
			if (r) {
				silead_inval_cache(s);
				return r;
			}
		}
	}

	for (i = 0; i < dlen; i++, s->fw_off++) {
		u32 row, col;

		if (s->fw_off >= SIL_FRAME_OUT_LEN) {
			out[i] = 0;
			continue;
		}
		row = s->fw_off / SIL_FRAME_OUT_W;
		col = s->fw_off % SIL_FRAME_OUT_W;
		if (!s->fw_nrows || row < s->fw_row0 ||
		    row >= s->fw_row0 + s->fw_nrows) {
			r = silead_frame_fetch(s, ctrl, row);
			if (r) {
				silead_inval_cache(s);
				return r;
			}
		}
		out[i] = silead_frame_pixel(s, row - s->fw_row0, col);
	}

	if (s->fw_off >= SIL_FRAME_OUT_LEN) {
		s->fw_state = SIL_FW_IDLE;
		if (sil_frame_stats)
			pr_info_ratelimited("%s: frame %lld us, %u ipc, %u rows/xfer\n",
					    __func__,
					    ktime_us_delta(ktime_get(), s->fw_t0),
					    s->fw_ipc, s->fw_n);
	}
	return 0;
}

static int silead_spi_write_xfer(struct silead_ctx *s, union fp_spi_ctrl ctrl,
				 u8 *tx, u32 len)
{
	bool is_page_wr = false;
	u32 page_val = 0;
	int r;

	if (len > SIL_SPI_MAX_WR)
		return -EMSGSIZE;

	if (len >= 6) {
		u32 val = get_unaligned_le32(tx + 2);

		if (tx[0] == SIL_REG_PAGE) {
			is_page_wr = true;
			page_val = val;
			s->page = val;
			s->fw_state = val ? SIL_FW_IDLE : SIL_FW_ARMED;
		} else {
			s->fw_state = SIL_FW_IDLE;
			if (tx[0] == SIL_WIN_REG && s->page == SIL_WIN_PAGE) {
				s->win = val;
				s->mode_cur = SIL_MODE_UNKNOWN;
			} else if (s->page == (0xff080000 >> 7) &&
				   (tx[0] == 0x54 || tx[0] == 0x00)) {
				s->mode_cur = SIL_MODE_UNKNOWN;
			}
		}
	} else {
		s->fw_state = SIL_FW_IDLE;
	}

	if (tx[0] == SIL_REG_PAGE)
		s->first_read = true;

	r = silead_spi_tx(ctrl, tx, len);
	if (r) {
		silead_inval_cache(s);
		return r;
	}
	if (is_page_wr)
		s->cur_page = page_val;
	return 0;
}

static int silead_spi_xfer(struct fp_data *fp, u8 *tx, u8 *rx, u32 len)
{
	struct silead_ctx *s = fp->silead;
	union fp_spi_ctrl ctrl = silead_spi_ctrl(fp);
	u32 hdr, hdr_tx, dlen, off, n, chunk, ipcs = 0;
	ktime_t t0;
	u8 hb[3];
	int r;

	if (len < 2)
		return -EINVAL;

	if (tx[1] == 0xff)
		return silead_spi_write_xfer(s, ctrl, tx, len);
	if (tx[1] != 0x00)
		return -EINVAL;

	if (len == 6 || len == 7)
		hdr = len - 4;
	else
		hdr = (s->first_read && tx[0] < 0x80 && tx[0] != 3) ? 3 : 2;
	s->first_read = false;
	if (len <= hdr)
		return -EINVAL;

	if (len > 7 && sil_frame_w36 && (s->win & 0xffff) == SIL_WIN_W36) {
		if (s->fw_state == SIL_FW_ARMED && tx[0] != 0)
			s->fw_state = SIL_FW_IDLE;
		if (s->fw_state != SIL_FW_IDLE)
			return silead_frame_stream_read(s, ctrl, hdr, len, rx);
	} else {
		s->fw_state = SIL_FW_IDLE;
	}

	hb[0] = tx[0];
	hb[1] = 0x00;
	hb[2] = 0x00;
	hdr_tx = hdr;
	if (hdr == 3) {
		if (!sil_hdr3_prime) {
			pr_err("%s: tx_len 3 read requires sil_hdr3_prime\n", __func__);
			return -EINVAL;
		}
		r = silead_spi_tx(ctrl, hb, 2);
		if (r) {
			silead_inval_cache(s);
			return r;
		}
		hdr_tx = 2;
	}

	chunk = clamp(sil_rd_chunk, 1, SIL_FW_RX_MAX);
	dlen = len - hdr;
	t0 = ktime_get();

	for (off = 0; off < dlen; off += n) {
		n = min(chunk, dlen - off);
		ipcs++;
		r = mcu_spi_rw(SIL_SPI_BUS, ctrl, hb, off ? 2 : hdr_tx,
			       rx + hdr + off, n);
		if (r) {
			silead_inval_cache(s);
			return -EIO;
		}
	}

	if (sil_frame_stats && dlen >= 256)
		pr_info_ratelimited("%s: bulk %u B, %lld us, %u ipc, chunk %u\n",
				    __func__, dlen,
				    ktime_us_delta(ktime_get(), t0),
				    ipcs, chunk);
	return 0;
}

static long silead_spi_message(struct fp_data *fp, unsigned int cmd,
			       void __user *argp, bool compat)
{
	struct silead_ctx *s = fp->silead;
	unsigned int size = _IOC_SIZE(cmd);
	unsigned int cnt = size / sizeof(struct spi_ioc_transfer);
	struct spi_ioc_transfer *xf;
	long total = 0;
	unsigned int i;
	int r = 0;

	if (size % sizeof(struct spi_ioc_transfer) || cnt > SIL_SPI_MAX_MSGS)
		return -EINVAL;
	if (!cnt)
		return 0;

	xf = memdup_user(argp, size);
	if (IS_ERR(xf))
		return PTR_ERR(xf);

	silead_vote_acquire(s);
	for (i = 0; i < cnt; i++) {
		u32 len = xf[i].len;
		void __user *utx;
		void __user *urx;
		u8 *tx, *rx;

		if (!len)
			continue;
		if (len > SIL_SPI_MAX_XFER || !xf[i].tx_buf) {
			r = -EINVAL;
			break;
		}
		if (compat) {
			utx = compat_ptr((compat_uptr_t)xf[i].tx_buf);
			urx = compat_ptr((compat_uptr_t)xf[i].rx_buf);
		} else {
			utx = (void __user *)(uintptr_t)xf[i].tx_buf;
			urx = (void __user *)(uintptr_t)xf[i].rx_buf;
		}

		tx = kmalloc(len, GFP_KERNEL);
		rx = kzalloc(len, GFP_KERNEL);
		if (!tx || !rx) {
			r = -ENOMEM;
		} else if (copy_from_user(tx, utx, len)) {
			r = -EFAULT;
		} else {
			r = silead_spi_xfer(fp, tx, rx, len);
			if (!r && xf[i].rx_buf && copy_to_user(urx, rx, len))
				r = -EFAULT;
		}
		kfree(tx);
		kfree(rx);
		if (r)
			break;
		total += len;
	}
	silead_vote_release(s);
	kfree(xf);
	return r ? r : total;
}

long silead_spi_ioctl(struct fp_data *fp, unsigned int cmd, void __user *argp)
{
	struct silead_ctx *s = fp->silead;
	long ret = 0;
	u8 v8;
	u32 v32;

	if (!s)
		return -ENODEV;

	if (_IOC_NR(cmd) == 0 && _IOC_DIR(cmd) == _IOC_WRITE) {
		mutex_lock(&s->lock);
		ret = silead_spi_message(fp, cmd, argp, in_compat_syscall());
		mutex_unlock(&s->lock);
		return ret;
	}

	mutex_lock(&s->lock);
	switch (cmd) {
	case SPI_IOC_RD_MODE:
		ret = put_user(s->spi_mode, (u8 __user *)argp);
		break;
	case SPI_IOC_WR_MODE:
		ret = get_user(v8, (u8 __user *)argp);
		if (!ret) {
			s->spi_mode = v8;
			s->spi_mode32 = v8;
		}
		break;
	case SPI_IOC_RD_LSB_FIRST:
		ret = put_user(s->spi_lsb, (u8 __user *)argp);
		break;
	case SPI_IOC_WR_LSB_FIRST:
		ret = get_user(v8, (u8 __user *)argp);
		if (!ret)
			s->spi_lsb = !!v8;
		break;
	case SPI_IOC_RD_BITS_PER_WORD:
		ret = put_user(s->spi_bits, (u8 __user *)argp);
		break;
	case SPI_IOC_WR_BITS_PER_WORD:
		ret = get_user(v8, (u8 __user *)argp);
		if (!ret)
			s->spi_bits = v8 ? v8 : 8;
		break;
	case SPI_IOC_RD_MAX_SPEED_HZ:
		ret = put_user(s->spi_speed, (u32 __user *)argp);
		break;
	case SPI_IOC_WR_MAX_SPEED_HZ:
		ret = get_user(v32, (u32 __user *)argp);
		if (!ret && !v32)
			ret = -EINVAL;
		if (!ret)
			s->spi_speed = v32;
		break;
	case SPI_IOC_RD_MODE32:
		ret = put_user(s->spi_mode32, (u32 __user *)argp);
		break;
	case SPI_IOC_WR_MODE32:
		ret = get_user(v32, (u32 __user *)argp);
		if (!ret) {
			s->spi_mode32 = v32;
			s->spi_mode = v32 & 0xff;
		}
		break;
	default:
		ret = -ENOTTY;
		break;
	}
	mutex_unlock(&s->lock);
	return ret;
}
