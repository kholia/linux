// SPDX-License-Identifier: GPL-2.0-only
/*
 * CMT2300A Sub-GHz radio transceiver driver with character device interface
 *
 * Copyright (C) CMOSTEK SZ
 * Copyright (C) Tribo Consulting
 * Copyright (C) Dhiru Kholia
 *
 * Datasheet: CMT2300A rev. 1.8
 *
 * This driver provides both SPI device driver and character device interface
 * for userspace access via /dev/sub1g_dev00 device.
 *
 * This driver is based on https://github.com/Tribo-Consulting/hoperf-rfm300p work.
 */

#include <linux/cleanup.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/iopoll.h>
#include <linux/kref.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include "cmt2300a.h"

#define CMT2300A_CLK_HALF_NS	500
#define CMT2300A_FIFO_SETUP_US	2
#define CMT2300A_FIFO_HOLD_US	3
#define CMT2300A_FIFO_HIGH_US	5

#define CMT2300A_POLL_US	100
#define CMT2300A_MODE_TIMEOUT_US	5000
#define CMT2300A_RESET_TIMEOUT_US	20000
#define CMT2300A_TX_TIMEOUT_MS	1000

#define CMT2300A_FIFO_SIZE	32
#define CMT2300A_MAX_FIFO_SIZE	(2 * CMT2300A_FIFO_SIZE)

struct cmt2300a_data {
	struct device *dev;
	u8 config[CMT23_MODE_CTL];
	struct miscdevice miscdev;
	struct kref ref;
	struct gpio_desc *csb;
	struct gpio_desc *fcsb;
	struct gpio_desc *sclk;
	struct gpio_desc *sdio;
	int irq;

	/* Protects the bus, radio state and pending RX packet. */
	struct mutex lock;
	/* Serializes writers across the unlocked wait for TX_DONE. */
	struct mutex tx_lock;
	/* Serializes readers while a packet is copied to userspace. */
	struct mutex rx_lock;
	struct completion tx_done;
	wait_queue_head_t rx_wait;
	bool removed;
	bool transmitting;
	int tx_result;
	u8 rx_packet[CMT2300A_MAX_FIFO_SIZE - 1];
	size_t rx_len;
	unsigned long rx_seq;
	unsigned long rx_packets;
	unsigned long tx_packets;
	s8 last_rssi;
};

static const u8 cmt2300a_cmt_bank[] = {
	0x00, 0x66, 0xEC, 0x1D, 0x70, 0x80, 0x14, 0x08, 0x11, 0x02, 0x02, 0x00
};

static const u8 cmt2300a_system_bank[] = {
	0xAE, 0xE0, 0x55, 0x00, 0x00, 0xF4, 0x10, 0xE2, 0x42, 0x20, 0x00, 0x81
};

static const u8 cmt2300a_freq_bank[] = {
	0x42, 0x16, 0x16, 0x8D, 0x42, 0x0B, 0xBD, 0x1C
};

static const u8 cmt2300a_datarate_bank[] = {
	0x1F, 0xF8, 0x61, 0x10, 0xE3, 0x24, 0x12, 0x0A, 0x9F, 0x4B, 0x29, 0x29,
	0xC0, 0x08, 0x02, 0x53, 0x18, 0x00, 0xB4, 0x00, 0x00, 0x01, 0x00, 0x00
};

static const u8 cmt2300a_baseband_bank[] = {
	0x12, 0x04, 0x00, 0xAA, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0xD4, 0xAD, 0x01, 0x1F, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x61, 0xFF, 0x00, 0x00, 0x1F, 0x10
};

static const u8 cmt2300a_tx_bank[] = {
	0x70, 0xE7, 0x12, 0x00, 0x02, 0x30, 0x00, 0x8A, 0x18, 0x3F, 0x7F
};

/*
 * A register read needs SDIO to turn around before the final falling
 * edge of the address. Keep SCLK high when shift_out() returns so the
 * caller can release SDIO in time.
 */
static void cmt2300a_shift_out(struct cmt2300a_data *data, u8 value)
{
	int bit;

	for (bit = 7; bit >= 0; bit--) {
		gpiod_set_value_cansleep(data->sclk, 0);
		gpiod_set_value_cansleep(data->sdio, !!(value & BIT(bit)));
		ndelay(CMT2300A_CLK_HALF_NS);
		gpiod_set_value_cansleep(data->sclk, 1);
		ndelay(CMT2300A_CLK_HALF_NS);
	}
}

static int cmt2300a_shift_in(struct cmt2300a_data *data)
{
	int bit, ret, value = 0;

	for (bit = 7; bit >= 0; bit--) {
		gpiod_set_value_cansleep(data->sclk, 0);
		ndelay(CMT2300A_CLK_HALF_NS);
		gpiod_set_value_cansleep(data->sclk, 1);
		ret = gpiod_get_value_cansleep(data->sdio);
		if (ret < 0)
			return ret;

		value = (value << 1) | ret;
		ndelay(CMT2300A_CLK_HALF_NS);
	}

	return value;
}

static void cmt2300a_end_transfer(struct cmt2300a_data *data,
				  struct gpio_desc *select)
{
	gpiod_set_value_cansleep(data->sclk, 0);
	if (select == data->fcsb)
		udelay(CMT2300A_FIFO_HOLD_US);
	else
		ndelay(CMT2300A_CLK_HALF_NS);

	gpiod_set_value_cansleep(select, 1);
	if (select == data->fcsb)
		udelay(CMT2300A_FIFO_HIGH_US);
	else
		ndelay(CMT2300A_CLK_HALF_NS);
}

static int cmt2300a_begin_reg(struct cmt2300a_data *data, u8 command)
{
	int ret;

	ret = gpiod_direction_output(data->sdio, 1);
	if (ret)
		return ret;

	gpiod_set_value_cansleep(data->csb, 0);
	ndelay(CMT2300A_CLK_HALF_NS);
	cmt2300a_shift_out(data, command);

	return 0;
}

static int cmt2300a_write_reg(struct cmt2300a_data *data, u8 reg, u8 value)
{
	int ret;

	lockdep_assert_held(&data->lock);

	ret = cmt2300a_begin_reg(data, reg);
	if (ret)
		return ret;

	cmt2300a_shift_out(data, value);
	cmt2300a_end_transfer(data, data->csb);

	return 0;
}

static int cmt2300a_read_reg(struct cmt2300a_data *data, u8 reg)
{
	int ret;

	lockdep_assert_held(&data->lock);

	ret = cmt2300a_begin_reg(data, reg | BIT(7));
	if (ret)
		return ret;

	ret = gpiod_direction_input(data->sdio);
	if (!ret)
		ret = cmt2300a_shift_in(data);

	cmt2300a_end_transfer(data, data->csb);

	return ret;
}

static int cmt2300a_update_bits(struct cmt2300a_data *data, u8 reg,
				u8 mask, u8 value)
{
	int ret;

	ret = cmt2300a_read_reg(data, reg);
	if (ret < 0)
		return ret;

	return cmt2300a_write_reg(data, reg, (ret & ~mask) | value);
}

/*
 * Datasheet section 5.2.1 requires an FCSB pulse for every byte.
 * Allow one clock period before the first rising edge, at least 2 us
 * after the final falling edge, and at least 4 us between FIFO accesses.
 */
static int cmt2300a_fifo_byte(struct cmt2300a_data *data, bool read, u8 value)
{
	int ret;

	lockdep_assert_held(&data->lock);

	if (read)
		ret = gpiod_direction_input(data->sdio);
	else
		ret = gpiod_direction_output(data->sdio, 1);
	if (ret)
		return ret;

	gpiod_set_value_cansleep(data->fcsb, 0);
	udelay(CMT2300A_FIFO_SETUP_US);
	if (read)
		ret = cmt2300a_shift_in(data);
	else
		cmt2300a_shift_out(data, value);

	cmt2300a_end_transfer(data, data->fcsb);

	return ret;
}

static int cmt2300a_wait_mode(struct cmt2300a_data *data, u8 mode,
			      unsigned int timeout_us)
{
	int status, ret;

	ret = read_poll_timeout(cmt2300a_read_reg, status,
				status < 0 || (status & MODE_MASK_STA) == mode,
				CMT2300A_POLL_US, timeout_us, false,
				data, CMT23_MODE_STA);
	return status < 0 ? status : ret;
}

static int cmt2300a_set_mode(struct cmt2300a_data *data, u8 command, u8 mode)
{
	int ret;

	ret = cmt2300a_write_reg(data, CMT23_MODE_CTL, command);
	if (ret)
		return ret;

	return cmt2300a_wait_mode(data, mode, CMT2300A_MODE_TIMEOUT_US);
}

static int cmt2300a_clear_interrupts(struct cmt2300a_data *data)
{
	int ret;

	ret = cmt2300a_write_reg(data, CMT23_INT_CLR1,
				 TX_DONE_CLR | SLEEP_TIMEOUT_CLR | RX_TIMEOUT_CLR);
	if (ret)
		return ret;

	return cmt2300a_write_reg(data, CMT23_INT_CLR2, 0xff);
}

static int cmt2300a_configure_irq(struct cmt2300a_data *data, u8 source, u8 enable)
{
	int ret;

	ret = cmt2300a_clear_interrupts(data);
	if (ret)
		return ret;

	ret = cmt2300a_update_bits(data, CMT23_INT2_CTL, (u8)~INT_MASK, source);
	if (ret)
		return ret;

	return cmt2300a_write_reg(data, CMT23_INT_EN, enable);
}

static int cmt2300a_select_fifo(struct cmt2300a_data *data, bool tx)
{
	u8 mask = SPI_FIFO_RD_WR_SEL | FIFO_RX_TX_SEL;
	int ctl, ret;

	ctl = cmt2300a_read_reg(data, CMT23_FIFO_CTL);
	if (ctl < 0)
		return ctl;

	/*
	 * Always enable FIFO sharing: the whole 64-byte FIFO is then available
	 * to whichever direction is selected. Needed for frames longer than
	 * 32 bytes (e.g. Tapo S200B button-press frames are 38 bytes on air).
	 */
	ret = cmt2300a_write_reg(data, CMT23_FIFO_CTL,
				 (ctl & ~mask) | FIFO_SHARE_EN |
				 (tx ? mask : 0));
	if (ret)
		return ret;

	return CMT2300A_MAX_FIFO_SIZE;
}

static int cmt2300a_enter_rx(struct cmt2300a_data *data)
{
	int ret;

	ret = cmt2300a_select_fifo(data, false);
	if (ret < 0)
		return ret;

	ret = cmt2300a_write_reg(data, CMT23_FIFO_CLR, FIFO_CLR_RX);
	if (ret)
		return ret;

	ret = cmt2300a_configure_irq(data, INT_PKT_DONE,
				     CRC_PASS_EN | PKT_DONE_EN |
				     PREAMBLE_PASS_EN | SYNC_PASS_EN);
	if (ret)
		return ret;

	return cmt2300a_set_mode(data, MODE_GO_RX, MODE_STA_RX);
}

static int cmt2300a_receive(struct cmt2300a_data *data, u8 *packet)
{
	int capacity, flags, len, i, ret;

	ret = cmt2300a_read_reg(data, CMT23_FIFO_CTL);
	if (ret < 0)
		return ret;
	capacity = ret & FIFO_SHARE_EN ?
		   CMT2300A_MAX_FIFO_SIZE : CMT2300A_FIFO_SIZE;

	flags = cmt2300a_read_reg(data, CMT23_FIFO_FLG);
	if (flags < 0)
		return flags;
	if (!(flags & RX_FIFO_NMTY_FLAG))
		return 0;
	if (flags & RX_FIFO_OV_FLAG) {
		ret = cmt2300a_write_reg(data, CMT23_FIFO_CLR, FIFO_CLR_RX);
		return ret ? ret : -EOVERFLOW;
	}

	len = cmt2300a_fifo_byte(data, true, 0);
	if (len < 0)
		return len;

	if (len >= capacity) {
		ret = cmt2300a_write_reg(data, CMT23_FIFO_CLR, FIFO_CLR_RX);
		return ret ? ret : -EMSGSIZE;
	}

	for (i = 0; i < len; i++) {
		ret = cmt2300a_fifo_byte(data, true, 0);
		if (ret < 0)
			return ret;
		packet[i] = ret;
	}

	return len;
}

static int cmt2300a_start_tx(struct cmt2300a_data *data, const u8 *packet,
			     size_t len)
{
	int capacity, ret;
	size_t i;

	ret = cmt2300a_set_mode(data, MODE_GO_STBY, MODE_STA_STBY);
	if (ret)
		return ret;

	capacity = cmt2300a_select_fifo(data, true);
	if (capacity < 0)
		return capacity;
	if (len > (size_t)capacity)
		return -EMSGSIZE;

	ret = cmt2300a_write_reg(data, CMT23_FIFO_CLR, FIFO_CLR_TX);
	if (ret)
		return ret;

	/* Use variable-length packets and clear the high length bits. */
	ret = cmt2300a_update_bits(data, CMT23_PKT_CTRL1, 0x71, BIT(0));
	if (ret)
		return ret;

	ret = cmt2300a_write_reg(data, CMT23_PKT_LEN, len);
	if (ret)
		return ret;

	for (i = 0; i < len; i++) {
		ret = cmt2300a_fifo_byte(data, false, packet[i]);
		if (ret)
			return ret;
	}

	ret = cmt2300a_configure_irq(data, INT_TX_DONE, TX_DONE_EN);
	if (ret)
		return ret;

	/* A short packet can finish before a status poll sees TX. */
	return cmt2300a_write_reg(data, CMT23_MODE_CTL, MODE_GO_TX);
}

static irqreturn_t cmt2300a_irq_thread(int irq, void *dev_id)
{
	struct cmt2300a_data *data = dev_id;
	u8 packet[sizeof(data->rx_packet)];
	int flags, len, rssi, ret, clear;

	mutex_lock(&data->lock);
	if (data->removed)
		goto out_unlock;

	if (data->transmitting) {
		flags = cmt2300a_read_reg(data, CMT23_INT_CLR1);
		if (flags >= 0 && !(flags & TX_DONE_FLAG))
			goto out_unlock;

		ret = cmt2300a_clear_interrupts(data);
		data->tx_result = flags < 0 ? flags : ret;
		complete(&data->tx_done);
		goto out_unlock;
	}

	flags = cmt2300a_read_reg(data, CMT23_INT_FLG);
	if (flags < 0) {
		ret = flags;
		goto clear_irq;
	}

	ret = 0;
	if (flags & RX_DONE_FLAG) {
		rssi = cmt2300a_read_reg(data, CMT23_RSSI_DBM);
		len = cmt2300a_receive(data, packet);
		if (len > 0 && rssi >= 0) {
			memcpy(data->rx_packet, packet, len);
			data->last_rssi = rssi - 128;
			data->rx_packets++;
			data->rx_seq++;
			WRITE_ONCE(data->rx_len, len);
			wake_up_interruptible(&data->rx_wait);
		}
		ret = len < 0 ? len : min(rssi, 0);
	}

clear_irq:
	clear = cmt2300a_clear_interrupts(data);
	if (!ret)
		ret = clear;
	if (ret)
		dev_err_ratelimited(data->dev, "RX interrupt failed: %d\n", ret);
out_unlock:
	mutex_unlock(&data->lock);
	return IRQ_HANDLED;
}

static int cmt2300a_init_radio(struct cmt2300a_data *data)
{
	int ret;
	u8 reg;

	ret = cmt2300a_write_reg(data, CMT23_SOFTRST, 0xff);
	if (ret)
		return ret;

	/* Reset restarts the crystal and block calibrations (section 5.3.1). */
	fsleep(1000);
	ret = cmt2300a_wait_mode(data, MODE_STA_SLEEP, CMT2300A_RESET_TIMEOUT_US);
	if (ret)
		return ret;

	ret = cmt2300a_set_mode(data, MODE_GO_STBY, MODE_STA_STBY);
	if (ret)
		return ret;

	ret = cmt2300a_update_bits(data, CMT23_MODE_STA,
				   EEP_CPY_DIS | RSTN_IN_EN, EEP_CPY_DIS);
	if (ret)
		return ret;

	for (reg = 0; reg < ARRAY_SIZE(data->config); reg++) {
		ret = cmt2300a_write_reg(data, reg, data->config[reg]);
		if (ret)
			return ret;
	}

	ret = cmt2300a_update_bits(data, CMT23_INT1_CTL,
				   RF_SWT1_EN | RF_SWT2_EN, RF_SWT1_EN);
	if (ret)
		return ret;

	ret = cmt2300a_write_reg(data, CMT23_IO_SEL, GPIO3_INT2);
	if (ret)
		return ret;

	ret = cmt2300a_update_bits(data, CMT23_DUTY_CTL, (u8)~DUTY_MASK, 0);
	if (ret)
		return ret;

	return cmt2300a_enter_rx(data);
}

static int cmt2300a_restore_rx(struct cmt2300a_data *data)
{
	int ret;

	ret = cmt2300a_set_mode(data, MODE_GO_STBY, MODE_STA_STBY);
	if (ret)
		return ret;

	ret = cmt2300a_write_reg(data, CMT23_PKT_CTRL1,
				 data->config[CMT23_PKT_CTRL1]);
	if (ret)
		return ret;

	ret = cmt2300a_write_reg(data, CMT23_PKT_LEN,
				 data->config[CMT23_PKT_LEN]);
	if (ret)
		return ret;

	return cmt2300a_enter_rx(data);
}

static void cmt2300a_free(struct kref *ref)
{
	struct cmt2300a_data *data = container_of(ref, struct cmt2300a_data, ref);

	kfree(data);
}

static void cmt2300a_put(void *arg)
{
	struct cmt2300a_data *data = arg;

	kref_put(&data->ref, cmt2300a_free);
}

static int cmt2300a_open(struct inode *inode, struct file *file)
{
	struct cmt2300a_data *data;

	data = container_of(file->private_data, struct cmt2300a_data, miscdev);
	kref_get(&data->ref);
	file->private_data = data;

	return stream_open(inode, file);
}

static int cmt2300a_release(struct inode *inode, struct file *file)
{
	cmt2300a_put(file->private_data);

	return 0;
}

static ssize_t cmt2300a_read(struct file *file, char __user *buf,
			     size_t count, loff_t *pos)
{
	struct cmt2300a_data *data = file->private_data;
	u8 packet[sizeof(data->rx_packet)];
	unsigned long seq;
	ssize_t ret;

	if (!count)
		return 0;

	ret = mutex_lock_interruptible(&data->rx_lock);
	if (ret)
		return ret;

	for (;;) {
		ret = wait_event_interruptible(data->rx_wait,
					       READ_ONCE(data->rx_len) ||
					       READ_ONCE(data->removed));
		if (ret)
			goto out_unlock_reader;

		mutex_lock(&data->lock);
		if (data->removed) {
			ret = -ENODEV;
			break;
		}

		if (data->rx_len) {
			ret = min(count, data->rx_len);
			seq = data->rx_seq;
			memcpy(packet, data->rx_packet, ret);
			mutex_unlock(&data->lock);

			if (copy_to_user(buf, packet, ret)) {
				ret = -EFAULT;
				goto out_unlock_reader;
			}

			mutex_lock(&data->lock);
			if (seq == data->rx_seq)
				WRITE_ONCE(data->rx_len, 0);
			break;
		}

		mutex_unlock(&data->lock);
	}

	mutex_unlock(&data->lock);
out_unlock_reader:
	mutex_unlock(&data->rx_lock);
	return ret;
}

static ssize_t cmt2300a_write(struct file *file, const char __user *buf,
			      size_t count, loff_t *pos)
{
	struct cmt2300a_data *data = file->private_data;
	u8 packet[CMT2300A_MAX_FIFO_SIZE];
	unsigned long timeout = msecs_to_jiffies(CMT2300A_TX_TIMEOUT_MS);
	int ret, restore;

	if (!count)
		return 0;
	if (count > sizeof(packet))
		return -EMSGSIZE;
	if (copy_from_user(packet, buf, count))
		return -EFAULT;

	ret = mutex_lock_interruptible(&data->tx_lock);
	if (ret)
		return ret;

	mutex_lock(&data->lock);
	if (data->removed) {
		ret = -ENODEV;
		goto out_unlock;
	}

	reinit_completion(&data->tx_done);
	data->transmitting = true;
	ret = cmt2300a_start_tx(data, packet, count);
	if (!ret) {
		mutex_unlock(&data->lock);
		ret = wait_for_completion_interruptible_timeout(&data->tx_done,
								timeout);
		mutex_lock(&data->lock);
		if (data->removed) {
			ret = -ENODEV;
			goto out_unlock;
		}

		if (ret > 0) {
			ret = data->tx_result;
			if (!ret)
				data->tx_packets++;
		} else if (!ret) {
			ret = -ETIMEDOUT;
		}
	}

	data->transmitting = false;
	restore = ret == -ETIMEDOUT ? ret : cmt2300a_restore_rx(data);
	if (restore) {
		dev_warn_ratelimited(data->dev, "Resetting radio after TX failure: %d\n",
				     restore);
		restore = cmt2300a_init_radio(data);
		if (restore)
			dev_err_ratelimited(data->dev, "Radio recovery failed: %d\n",
					    restore);
	}

out_unlock:
	mutex_unlock(&data->lock);
	mutex_unlock(&data->tx_lock);

	return ret ? ret : (ssize_t)count;
}

static const struct file_operations cmt2300a_fops = {
	.owner = THIS_MODULE,
	.open = cmt2300a_open,
	.release = cmt2300a_release,
	.read = cmt2300a_read,
	.write = cmt2300a_write,
};

static ssize_t rssi_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct cmt2300a_data *data = dev_get_drvdata(dev);

	guard(mutex)(&data->lock);
	return sysfs_emit(buf, "%d\n", data->last_rssi);
}
static DEVICE_ATTR_RO(rssi);

static ssize_t rx_packets_show(struct device *dev, struct device_attribute *attr,
			       char *buf)
{
	struct cmt2300a_data *data = dev_get_drvdata(dev);

	guard(mutex)(&data->lock);
	return sysfs_emit(buf, "%lu\n", data->rx_packets);
}
static DEVICE_ATTR_RO(rx_packets);

static ssize_t tx_packets_show(struct device *dev, struct device_attribute *attr,
			       char *buf)
{
	struct cmt2300a_data *data = dev_get_drvdata(dev);

	guard(mutex)(&data->lock);
	return sysfs_emit(buf, "%lu\n", data->tx_packets);
}
static DEVICE_ATTR_RO(tx_packets);

struct cmt2300a_bank {
	struct device_attribute attr;
	u8 base;
	u8 size;
	const u8 *defaults;
};

static ssize_t cmt2300a_bank_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct cmt2300a_data *data = dev_get_drvdata(dev);
	struct cmt2300a_bank *bank = container_of(attr, struct cmt2300a_bank, attr);
	ssize_t len = 0;
	int i, val;

	guard(mutex)(&data->lock);
	for (i = 0; i < bank->size; i++) {
		val = cmt2300a_read_reg(data, bank->base + i);
		if (val < 0)
			return val;
		len += sysfs_emit_at(buf, len, "%s0x%02x", i ? " " : "", val);
	}

	return len + sysfs_emit_at(buf, len, "\n");
}

static ssize_t cmt2300a_bank_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct cmt2300a_data *data = dev_get_drvdata(dev);
	struct cmt2300a_bank *bank = container_of(attr, struct cmt2300a_bank, attr);
	u8 values[sizeof(cmt2300a_baseband_bank)];
	int i = 0, ret, resume;
	char *token, *input;

	char *copy __free(kfree) = kstrndup(buf, count, GFP_KERNEL);

	if (!copy)
		return -ENOMEM;
	input = copy;

	while ((token = strsep(&input, " \t\n")) != NULL) {
		if (!*token)
			continue;
		if (i == bank->size)
			return -EINVAL;
		ret = kstrtou8(token, 0, &values[i++]);
		if (ret)
			return ret;
	}
	if (i != bank->size)
		return -EINVAL;

	guard(mutex)(&data->tx_lock);
	guard(mutex)(&data->lock);
	ret = cmt2300a_set_mode(data, MODE_GO_STBY, MODE_STA_STBY);
	if (ret)
		return ret;

	for (i = 0; i < bank->size; i++) {
		ret = cmt2300a_write_reg(data, bank->base + i, values[i]);
		if (ret)
			break;
		data->config[bank->base + i] = values[i];
	}

	resume = cmt2300a_enter_rx(data);
	if (!ret)
		ret = resume;

	return ret ? ret : (ssize_t)count;
}

static struct cmt2300a_bank cmt_bank = {
	.attr = __ATTR(cmt_bank, 0644, cmt2300a_bank_show,
		       cmt2300a_bank_store),
	.base = 0x00,
	.size = ARRAY_SIZE(cmt2300a_cmt_bank),
	.defaults = cmt2300a_cmt_bank,
};

static struct cmt2300a_bank system_bank = {
	.attr = __ATTR(system_bank, 0644, cmt2300a_bank_show,
		       cmt2300a_bank_store),
	.base = 0x0c,
	.size = ARRAY_SIZE(cmt2300a_system_bank),
	.defaults = cmt2300a_system_bank,
};

static struct cmt2300a_bank freq_bank = {
	.attr = __ATTR(freq_bank, 0644, cmt2300a_bank_show,
		       cmt2300a_bank_store),
	.base = 0x18,
	.size = ARRAY_SIZE(cmt2300a_freq_bank),
	.defaults = cmt2300a_freq_bank,
};

static struct cmt2300a_bank datarate_bank = {
	.attr = __ATTR(datarate_bank, 0644, cmt2300a_bank_show,
		       cmt2300a_bank_store),
	.base = 0x20,
	.size = ARRAY_SIZE(cmt2300a_datarate_bank),
	.defaults = cmt2300a_datarate_bank,
};

static struct cmt2300a_bank baseband_bank = {
	.attr = __ATTR(baseband_bank, 0644, cmt2300a_bank_show,
		       cmt2300a_bank_store),
	.base = 0x38,
	.size = ARRAY_SIZE(cmt2300a_baseband_bank),
	.defaults = cmt2300a_baseband_bank,
};

static struct cmt2300a_bank tx_bank = {
	.attr = __ATTR(tx_bank, 0644, cmt2300a_bank_show,
		       cmt2300a_bank_store),
	.base = 0x55,
	.size = ARRAY_SIZE(cmt2300a_tx_bank),
	.defaults = cmt2300a_tx_bank,
};

static const struct cmt2300a_bank * const cmt2300a_banks[] = {
	&cmt_bank, &system_bank, &freq_bank, &datarate_bank, &baseband_bank,
	&tx_bank,
};

static struct attribute *cmt2300a_attrs[] = {
	&dev_attr_rssi.attr,
	&dev_attr_rx_packets.attr,
	&dev_attr_tx_packets.attr,
	&cmt_bank.attr.attr,
	&system_bank.attr.attr,
	&freq_bank.attr.attr,
	&datarate_bank.attr.attr,
	&baseband_bank.attr.attr,
	&tx_bank.attr.attr,
	NULL,
};
ATTRIBUTE_GROUPS(cmt2300a);

static int cmt2300a_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	const struct cmt2300a_bank *bank;
	struct cmt2300a_data *data;
	struct gpio_desc *gpio;
	int i, ret;

	data = kzalloc(sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	kref_init(&data->ref);
	ret = devm_add_action_or_reset(dev, cmt2300a_put, data);
	if (ret)
		return ret;

	data->dev = dev;
	spi_set_drvdata(spi, data);
	mutex_init(&data->lock);
	mutex_init(&data->tx_lock);
	mutex_init(&data->rx_lock);
	init_waitqueue_head(&data->rx_wait);
	init_completion(&data->tx_done);

	data->csb = devm_gpiod_get(dev, "csb", GPIOD_OUT_HIGH);
	if (IS_ERR(data->csb))
		return dev_err_probe(dev, PTR_ERR(data->csb), "Failed to get CSB\n");

	data->fcsb = devm_gpiod_get(dev, "fcsb", GPIOD_OUT_HIGH);
	if (IS_ERR(data->fcsb))
		return dev_err_probe(dev, PTR_ERR(data->fcsb), "Failed to get FCSB\n");

	data->sclk = devm_gpiod_get(dev, "sclk", GPIOD_OUT_LOW);
	if (IS_ERR(data->sclk))
		return dev_err_probe(dev, PTR_ERR(data->sclk), "Failed to get SCLK\n");

	data->sdio = devm_gpiod_get(dev, "sdio", GPIOD_OUT_HIGH);
	if (IS_ERR(data->sdio))
		return dev_err_probe(dev, PTR_ERR(data->sdio), "Failed to get SDIO\n");

	gpio = devm_gpiod_get_optional(dev, "gpio1", GPIOD_IN);
	if (IS_ERR(gpio))
		return dev_err_probe(dev, PTR_ERR(gpio), "Failed to get GPIO1\n");

	gpio = devm_gpiod_get_optional(dev, "gpio2", GPIOD_IN);
	if (IS_ERR(gpio))
		return dev_err_probe(dev, PTR_ERR(gpio), "Failed to get GPIO2\n");

	gpio = devm_gpiod_get(dev, "gpio3", GPIOD_IN);
	if (IS_ERR(gpio))
		return dev_err_probe(dev, PTR_ERR(gpio), "Failed to get GPIO3\n");

	data->irq = gpiod_to_irq(gpio);
	if (data->irq < 0)
		return dev_err_probe(dev, data->irq, "Failed to map GPIO3 IRQ\n");

	for (i = 0; i < ARRAY_SIZE(cmt2300a_banks); i++) {
		bank = cmt2300a_banks[i];
		memcpy(data->config + bank->base, bank->defaults, bank->size);
	}

	mutex_lock(&data->lock);
	ret = devm_request_threaded_irq(dev, data->irq, NULL, cmt2300a_irq_thread,
					IRQF_TRIGGER_RISING | IRQF_ONESHOT,
					dev_name(dev), data);
	if (!ret)
		ret = cmt2300a_init_radio(data);
	mutex_unlock(&data->lock);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to initialize radio\n");

	data->miscdev.minor = MISC_DYNAMIC_MINOR;
	data->miscdev.name = "sub1g_dev00";
	data->miscdev.fops = &cmt2300a_fops;
	data->miscdev.parent = dev;

	ret = misc_register(&data->miscdev);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to register misc device\n");

	return 0;
}

static void cmt2300a_remove(struct spi_device *spi)
{
	struct cmt2300a_data *data = spi_get_drvdata(spi);

	misc_deregister(&data->miscdev);

	mutex_lock(&data->lock);
	WRITE_ONCE(data->removed, true);
	cmt2300a_write_reg(data, CMT23_INT_EN, 0);
	cmt2300a_write_reg(data, CMT23_MODE_CTL, MODE_GO_SLEEP);
	mutex_unlock(&data->lock);

	complete(&data->tx_done);
	wake_up_interruptible(&data->rx_wait);
}

static const struct of_device_id cmt2300a_of_match[] = {
	{ .compatible = "cmostek,cmt2300a" },
	{}
};
MODULE_DEVICE_TABLE(of, cmt2300a_of_match);

static const struct spi_device_id cmt2300a_id[] = { { "cmt2300a", 0 }, {} };
MODULE_DEVICE_TABLE(spi, cmt2300a_id);

static struct spi_driver cmt2300a_driver = {
	.driver = {
		.name = "cmt2300a",
		.of_match_table = cmt2300a_of_match,
		.dev_groups = cmt2300a_groups,
	},
	.probe = cmt2300a_probe,
	.remove = cmt2300a_remove,
	.id_table = cmt2300a_id,
};

module_spi_driver(cmt2300a_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("CMOSTEK SZ");
MODULE_AUTHOR("Tribo Consulting");
MODULE_AUTHOR("Dhiru Kholia <dhiru@openwall.com>");
MODULE_DESCRIPTION(
	"CMT2300A Sub-GHz Radio Transceiver Driver with Interrupt-based TX/RX");
