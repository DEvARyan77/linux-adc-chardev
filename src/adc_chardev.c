/*
 * adc_chardev.c — Linux character device driver simulating an ADC
 *
 * Exposes /dev/adc0 with:
 *   read()   — drain samples from kfifo ring buffer
 *   ioctl()  — configure sample_rate, resolution, channel
 *   poll()   — userspace can wait for data with select/epoll
 *
 * A kernel timer fires at the configured sample_rate and pushes
 * synthetic ADC samples (sine wave + noise) into the kfifo,
 * simulating DMA-driven hardware interrupts from an STM32-style ADC.
 *
 * sysfs attributes (under /sys/class/adc_dev/adc0/):
 *   sample_rate   — Hz (1–100000)
 *   resolution    — bits (8, 10, 12, 16)
 *   channel       — ADC channel select (0–7)
 *   sample_count  — total samples produced (read-only)
 *   overflow_count— kfifo overflow events  (read-only)
 *
 * debugfs (under /sys/kernel/debug/adc_chardev/):
 *   stats         — buffer fill level, rates, overflow
 *   registers     — simulated ADC register dump
 *
 * Author: Dev Aryan <devaryan7766@gmail.com>
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/uaccess.h>
#include <linux/kfifo.h>
#include <linux/timer.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/debugfs.h>
#include <linux/math64.h>
#include <linux/random.h>

#include "adc_chardev.h"

static unsigned int default_sample_rate = 1000;  /* Hz */
module_param(default_sample_rate, uint, 0444);
MODULE_PARM_DESC(default_sample_rate, "Initial ADC sample rate in Hz (default 1000)");

static unsigned int fifo_size_exp = 12;           /* 2^12 = 4096 samples */
module_param(fifo_size_exp, uint, 0444);
MODULE_PARM_DESC(fifo_size_exp, "kfifo size as power-of-2 exponent (default 12 → 4096)");

#define ADC_DEV_NAME   "adc0"
#define ADC_CLASS_NAME "adc_dev"
#define ADC_MAX_CHANS  8

struct adc_dev {
	struct cdev         cdev;
	struct device      *device;
	struct class       *class;
	dev_t               devno;

	spinlock_t          cfg_lock;
	unsigned int        sample_rate;   /* Hz           */
	unsigned int        resolution;    /* bits: 8/10/12/16 */
	unsigned int        channel;       /* 0–7          */

	DECLARE_KFIFO_PTR(sample_fifo, u16);
	spinlock_t          fifo_lock;
	wait_queue_head_t   read_wq;

	struct timer_list   sample_timer;
	unsigned long       timer_period_jiffies;

	atomic64_t          sample_count;
	atomic64_t          overflow_count;

	unsigned int        wave_phase;    /* 0–359 degrees */

	struct dentry      *dbg_dir;
};

static struct adc_dev *g_adc; 

static const u16 sine_lut[256] = {
	2048,2098,2148,2198,2248,2298,2347,2396,2445,2493,2540,2587,2633,2678,
	2722,2765,2807,2848,2888,2927,2965,3001,3036,3070,3102,3133,3163,3191,
	3218,3243,3267,3289,3309,3328,3345,3360,3374,3386,3396,3405,3412,3417,
	3420,3422,3422,3420,3416,3410,3403,3394,3383,3370,3355,3339,3321,3302,
	3281,3258,3234,3208,3181,3153,3123,3092,3059,3026,2991,2955,2918,2880,
	2841,2801,2760,2718,2675,2632,2587,2542,2496,2450,2403,2355,2307,2258,
	2209,2160,2110,2060,2010,1959,1909,1858,1808,1757,1707,1657,1607,1557,
	1508,1459,1411,1363,1316,1270,1224,1179,1135,1092,1050,1009,969,930,
	892,856,821,787,754,723,694,666,639,614,591,569,549,531,514,499,
	486,474,464,455,449,444,440,439,439,441,445,451,458,467,478,491,
	505,521,539,558,579,602,626,652,679,708,738,769,802,836,871,907,
	945,983,1023,1063,1104,1146,1188,1231,1275,1319,1364,1409,1454,1499,
	1545,1591,1637,1683,1729,1775,1821,1867,1913,1958,2004,2048,2048,2048,
	2048,2048,2048,2048,2048,2048,2048,2048,2048,2048,2048,2048,2048,2048,
	2048,2048,2048,2048,2048,2048,2048,2048,2048,2048,2048,2048,2048,2048,
	2048,2048,2048,2048,2048,2048,2048,2048,2048,2048,2048,2048,2048,2048,
	2048,2048,2048,2048,2048,2048,2048,2048,2048,2048,2048,2048,2048,2048,
	2048,2048,2048,2048,2048,2048,2048,2048,2048,2048,2048,2048,2048,2048,
	2048,2048,2048,2048
};

static void adc_timer_callback(struct timer_list *t)
{
	struct adc_dev *dev = from_timer(dev, t, sample_timer);
	unsigned long flags;
	u16 sample, noise;
	unsigned int res, ch;

	spin_lock_irqsave(&dev->cfg_lock, flags);
	res = dev->resolution;
	ch  = dev->channel;
	spin_unlock_irqrestore(&dev->cfg_lock, flags);

	sample = sine_lut[dev->wave_phase & 0xFF];
	get_random_bytes(&noise, sizeof(noise));
	noise  = (noise & 0x1F) - 16;              /* ±16 LSB noise */
	sample = clamp_t(int, (int)sample + noise, 0, (1 << res) - 1);

	if (res > 12)
		sample <<= (res - 12);
	else if (res < 12)
		sample >>= (12 - res);

	dev->wave_phase = (dev->wave_phase + 1) & 0xFF;

	spin_lock_irqsave(&dev->fifo_lock, flags);
	if (kfifo_is_full(&dev->sample_fifo)) {
		atomic64_inc(&dev->overflow_count);
		u16 dropped;
		kfifo_get(&dev->sample_fifo, &dropped);
	}
	kfifo_put(&dev->sample_fifo, sample);
	spin_unlock_irqrestore(&dev->fifo_lock, flags);

	atomic64_inc(&dev->sample_count);
	wake_up_interruptible(&dev->read_wq);

	mod_timer(&dev->sample_timer,
		  jiffies + dev->timer_period_jiffies);
}


static int adc_open(struct inode *inode, struct file *filp)
{
	filp->private_data = g_adc;
	return 0;
}

static int adc_release(struct inode *inode, struct file *filp)
{
	return 0;
}

/*
 * read() — copy as many u16 samples as fit into the user buffer.
 * Blocks if FIFO is empty (unless O_NONBLOCK).
 */
static ssize_t adc_read(struct file *filp, char __user *buf,
			size_t count, loff_t *ppos)
{
	struct adc_dev *dev = filp->private_data;
	unsigned int copied;
	int ret;

	if (count < sizeof(u16))
		return -EINVAL;

	count = (count / sizeof(u16)) * sizeof(u16);

	if (filp->f_flags & O_NONBLOCK) {
		if (kfifo_is_empty(&dev->sample_fifo))
			return -EAGAIN;
	} else {
		ret = wait_event_interruptible(dev->read_wq,
					       !kfifo_is_empty(&dev->sample_fifo));
		if (ret)
			return ret;
	}

	ret = kfifo_to_user(&dev->sample_fifo, buf, count, &copied);
	if (ret)
		return ret;

	return copied;
}

static __poll_t adc_poll(struct file *filp, poll_table *wait)
{
	struct adc_dev *dev = filp->private_data;

	poll_wait(filp, &dev->read_wq, wait);
	if (!kfifo_is_empty(&dev->sample_fifo))
		return EPOLLIN | EPOLLRDNORM;
	return 0;
}

static long adc_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct adc_dev *dev = filp->private_data;
	struct adc_config cfg;
	unsigned long flags;

	switch (cmd) {
	case ADC_IOCTL_GET_CONFIG:
		spin_lock_irqsave(&dev->cfg_lock, flags);
		cfg.sample_rate = dev->sample_rate;
		cfg.resolution  = dev->resolution;
		cfg.channel     = dev->channel;
		spin_unlock_irqrestore(&dev->cfg_lock, flags);
		if (copy_to_user((void __user *)arg, &cfg, sizeof(cfg)))
			return -EFAULT;
		return 0;

	case ADC_IOCTL_SET_CONFIG:
		if (copy_from_user(&cfg, (void __user *)arg, sizeof(cfg)))
			return -EFAULT;
		if (cfg.sample_rate < 1 || cfg.sample_rate > 100000)
			return -EINVAL;
		if (cfg.resolution != 8 && cfg.resolution != 10 &&
		    cfg.resolution != 12 && cfg.resolution != 16)
			return -EINVAL;
		if (cfg.channel >= ADC_MAX_CHANS)
			return -EINVAL;

		spin_lock_irqsave(&dev->cfg_lock, flags);
		dev->sample_rate = cfg.sample_rate;
		dev->resolution  = cfg.resolution;
		dev->channel     = cfg.channel;
		dev->timer_period_jiffies = max(1UL, HZ / cfg.sample_rate);
		spin_unlock_irqrestore(&dev->cfg_lock, flags);
		return 0;

	case ADC_IOCTL_FLUSH:
		spin_lock_irqsave(&dev->fifo_lock, flags);
		kfifo_reset(&dev->sample_fifo);
		spin_unlock_irqrestore(&dev->fifo_lock, flags);
		return 0;

	default:
		return -ENOTTY;
	}
}

static const struct file_operations adc_fops = {
	.owner          = THIS_MODULE,
	.open           = adc_open,
	.release        = adc_release,
	.read           = adc_read,
	.poll           = adc_poll,
	.unlocked_ioctl = adc_ioctl,
};


static ssize_t sample_rate_show(struct device *d, struct device_attribute *a,
				char *buf)
{
	return sysfs_emit(buf, "%u\n", g_adc->sample_rate);
}

static ssize_t sample_rate_store(struct device *d, struct device_attribute *a,
				 const char *buf, size_t count)
{
	unsigned int val;
	unsigned long flags;

	if (kstrtouint(buf, 10, &val) || val < 1 || val > 100000)
		return -EINVAL;

	spin_lock_irqsave(&g_adc->cfg_lock, flags);
	g_adc->sample_rate = val;
	g_adc->timer_period_jiffies = max(1UL, (unsigned long)(HZ / val));
	spin_unlock_irqrestore(&g_adc->cfg_lock, flags);
	return count;
}
static DEVICE_ATTR_RW(sample_rate);

static ssize_t resolution_show(struct device *d, struct device_attribute *a,
			       char *buf)
{
	return sysfs_emit(buf, "%u\n", g_adc->resolution);
}

static ssize_t resolution_store(struct device *d, struct device_attribute *a,
				const char *buf, size_t count)
{
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;
	if (val != 8 && val != 10 && val != 12 && val != 16)
		return -EINVAL;

	g_adc->resolution = val;
	return count;
}
static DEVICE_ATTR_RW(resolution);

static ssize_t channel_show(struct device *d, struct device_attribute *a,
			    char *buf)
{
	return sysfs_emit(buf, "%u\n", g_adc->channel);
}

static ssize_t channel_store(struct device *d, struct device_attribute *a,
			     const char *buf, size_t count)
{
	unsigned int val;

	if (kstrtouint(buf, 10, &val) || val >= ADC_MAX_CHANS)
		return -EINVAL;
	g_adc->channel = val;
	return count;
}
static DEVICE_ATTR_RW(channel);

static ssize_t sample_count_show(struct device *d, struct device_attribute *a,
				 char *buf)
{
	return sysfs_emit(buf, "%lld\n", atomic64_read(&g_adc->sample_count));
}
static DEVICE_ATTR_RO(sample_count);

static ssize_t overflow_count_show(struct device *d, struct device_attribute *a,
				   char *buf)
{
	return sysfs_emit(buf, "%lld\n", atomic64_read(&g_adc->overflow_count));
}
static DEVICE_ATTR_RO(overflow_count);

static struct attribute *adc_attrs[] = {
	&dev_attr_sample_rate.attr,
	&dev_attr_resolution.attr,
	&dev_attr_channel.attr,
	&dev_attr_sample_count.attr,
	&dev_attr_overflow_count.attr,
	NULL
};
ATTRIBUTE_GROUPS(adc);


static int adc_dbg_stats_show(struct seq_file *s, void *unused)
{
	struct adc_dev *dev = g_adc;
	unsigned long flags;
	unsigned int fill;

	spin_lock_irqsave(&dev->fifo_lock, flags);
	fill = kfifo_len(&dev->sample_fifo);
	spin_unlock_irqrestore(&dev->fifo_lock, flags);

	seq_printf(s, "sample_rate    : %u Hz\n",   dev->sample_rate);
	seq_printf(s, "resolution     : %u bits\n",  dev->resolution);
	seq_printf(s, "channel        : %u\n",        dev->channel);
	seq_printf(s, "fifo_fill      : %u / %u samples\n",
		   fill / sizeof(u16), kfifo_size(&dev->sample_fifo) / sizeof(u16));
	seq_printf(s, "total_samples  : %lld\n", atomic64_read(&dev->sample_count));
	seq_printf(s, "overflow_events: %lld\n", atomic64_read(&dev->overflow_count));
	seq_printf(s, "timer_period   : %lu jiffies (%lu ms)\n",
		   dev->timer_period_jiffies,
		   dev->timer_period_jiffies * 1000 / HZ);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(adc_dbg_stats);

static int adc_dbg_regs_show(struct seq_file *s, void *unused)
{
	struct adc_dev *dev = g_adc;
	seq_printf(s, "ADC_CR1  : 0x%08X  (RES=%u SCAN=1 EOCIE=1)\n",
		   0x00000600 | ((dev->resolution == 8  ? 2 :
				  dev->resolution == 10 ? 1 :
				  dev->resolution == 12 ? 0 : 3) << 24),
		   dev->resolution);
	seq_printf(s, "ADC_CR2  : 0x%08X  (ADON=1 DMA=1 CONT=0)\n", 0x00000103);
	seq_printf(s, "ADC_SMPR : 0x%08X  (SMP_CH%u=144cycles)\n",
		   0x5 << (dev->channel * 3), dev->channel);
	seq_printf(s, "ADC_SQR1 : 0x%08X  (L=1 SQ1=CH%u)\n",
		   dev->channel, dev->channel);
	seq_printf(s, "ADC_DR   : 0x%08X  (last sample)\n",
		   (unsigned int)(atomic64_read(&dev->sample_count) & 0xFFFF));
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(adc_dbg_regs);


static int __init adc_chardev_init(void)
{
	struct adc_dev *dev;
	int ret;

	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return -ENOMEM;
	g_adc = dev;

	ret = kfifo_alloc(&dev->sample_fifo,
			  (1 << fifo_size_exp) * sizeof(u16), GFP_KERNEL);
	if (ret)
		goto err_free;

	spin_lock_init(&dev->cfg_lock);
	spin_lock_init(&dev->fifo_lock);
	init_waitqueue_head(&dev->read_wq);
	atomic64_set(&dev->sample_count, 0);
	atomic64_set(&dev->overflow_count, 0);

	dev->sample_rate          = default_sample_rate;
	dev->resolution           = 12;
	dev->channel              = 0;
	dev->timer_period_jiffies = max(1UL, (unsigned long)(HZ / default_sample_rate));

	ret = alloc_chrdev_region(&dev->devno, 0, 1, ADC_DEV_NAME);
	if (ret)
		goto err_fifo;

	cdev_init(&dev->cdev, &adc_fops);
	dev->cdev.owner = THIS_MODULE;
	ret = cdev_add(&dev->cdev, dev->devno, 1);
	if (ret)
		goto err_chrdev;

	dev->class = class_create(ADC_CLASS_NAME);
	if (IS_ERR(dev->class)) {
		ret = PTR_ERR(dev->class);
		goto err_cdev;
	}

	dev->device = device_create_with_groups(dev->class, NULL, dev->devno,
						NULL, adc_groups, ADC_DEV_NAME);
	if (IS_ERR(dev->device)) {
		ret = PTR_ERR(dev->device);
		goto err_class;
	}

	dev->dbg_dir = debugfs_create_dir("adc_chardev", NULL);
	debugfs_create_file("stats",     0444, dev->dbg_dir, NULL, &adc_dbg_stats_fops);
	debugfs_create_file("registers", 0444, dev->dbg_dir, NULL, &adc_dbg_regs_fops);

	timer_setup(&dev->sample_timer, adc_timer_callback, 0);
	mod_timer(&dev->sample_timer, jiffies + dev->timer_period_jiffies);

	pr_info("adc_chardev: /dev/%s registered (major=%d, rate=%uHz, res=%ubit)\n",
		ADC_DEV_NAME, MAJOR(dev->devno),
		dev->sample_rate, dev->resolution);
	return 0;

err_class:
	class_destroy(dev->class);
err_cdev:
	cdev_del(&dev->cdev);
err_chrdev:
	unregister_chrdev_region(dev->devno, 1);
err_fifo:
	kfifo_free(&dev->sample_fifo);
err_free:
	kfree(dev);
	return ret;
}

static void __exit adc_chardev_exit(void)
{
	struct adc_dev *dev = g_adc;

	del_timer_sync(&dev->sample_timer);
	debugfs_remove_recursive(dev->dbg_dir);
	device_destroy(dev->class, dev->devno);
	class_destroy(dev->class);
	cdev_del(&dev->cdev);
	unregister_chrdev_region(dev->devno, 1);
	kfifo_free(&dev->sample_fifo);
	kfree(dev);
	pr_info("adc_chardev: unloaded\n");
}

module_init(adc_chardev_init);
module_exit(adc_chardev_exit);

MODULE_AUTHOR("Dev Aryan <devaryan7766@gmail.com>");
MODULE_DESCRIPTION("ADC character device driver — kfifo, sysfs, debugfs, ioctl");
MODULE_LICENSE("GPL v2");
