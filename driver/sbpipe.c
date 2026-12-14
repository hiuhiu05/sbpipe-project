#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/uaccess.h>
#include <linux/poll.h>

#define NDEVS       2
#define ATOMIC_MAX  64

static unsigned int capacity = 4096;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "Ring buffer capacity in bytes (default 4096)");

struct sbpipe_dev {
	char *buf;
	size_t cap;
	size_t head;        /* read index */
	size_t tail;        /* write index */
	size_t count;       /* bytes currently in buffer */
	unsigned int readers;
	unsigned int writers;
	struct mutex lock;
	wait_queue_head_t read_q;
	wait_queue_head_t write_q;
	struct cdev cdev;
};

static struct sbpipe_dev devs[NDEVS];
static dev_t base_dev;
static struct class *sb_class;

static inline dev_t sb_devt(int i)
{
	return MKDEV(MAJOR(base_dev), MINOR(base_dev) + i);
}

static int sbpipe_open(struct inode *inode, struct file *filp)
{
	struct sbpipe_dev *dev =
		container_of(inode->i_cdev, struct sbpipe_dev, cdev);

	filp->private_data = dev;
	return stream_open(inode, filp);
}

static int sbpipe_release(struct inode *inode, struct file *filp)
{
	return 0;
}

static ssize_t sbpipe_read(struct file *filp, char __user *ubuf,
			   size_t count, loff_t *ppos)
{
	return 0;
}

static ssize_t sbpipe_write(struct file *filp, const char __user *ubuf,
			    size_t count, loff_t *ppos)
{
	return count;
}

static const struct file_operations sbpipe_fops = {
	.owner   = THIS_MODULE,
	.open    = sbpipe_open,
	.release = sbpipe_release,
	.read    = sbpipe_read,
	.write   = sbpipe_write,
};

static int __init sbpipe_init(void)
{
	struct device *d;
	int i, ret;

	if (capacity < ATOMIC_MAX) {
		pr_err("sbpipe: capacity (%u) must be >= %u\n",
		       capacity, ATOMIC_MAX);
		return -EINVAL;
	}

	ret = alloc_chrdev_region(&base_dev, 0, NDEVS, "sbpipe");
	if (ret)
		return ret;

	sb_class = class_create("sbpipe");
	if (IS_ERR(sb_class)) {
		ret = PTR_ERR(sb_class);
		goto err_unregister;
	}

	for (i = 0; i < NDEVS; i++) {
		devs[i].buf = kmalloc(capacity, GFP_KERNEL);
		if (!devs[i].buf) {
			ret = -ENOMEM;
			goto err_devices;
		}
		devs[i].cap = capacity;
		devs[i].head = 0;
		devs[i].tail = 0;
		devs[i].count = 0;
		devs[i].readers = 0;
		devs[i].writers = 0;
		mutex_init(&devs[i].lock);
		init_waitqueue_head(&devs[i].read_q);
		init_waitqueue_head(&devs[i].write_q);

		cdev_init(&devs[i].cdev, &sbpipe_fops);
		devs[i].cdev.owner = THIS_MODULE;
		ret = cdev_add(&devs[i].cdev, sb_devt(i), 1);
		if (ret)
			goto err_buf;

		d = device_create(sb_class, NULL, sb_devt(i), NULL,
				  "sbpipe%d", i);
		if (IS_ERR(d)) {
			ret = PTR_ERR(d);
			goto err_cdev;
		}
	}

	pr_info("sbpipe: loaded major=%u devices=%d capacity=%u\n",
		MAJOR(base_dev), NDEVS, capacity);
	return 0;

err_cdev:
	cdev_del(&devs[i].cdev);
err_buf:
	kfree(devs[i].buf);
	devs[i].buf = NULL;
err_devices:
	while (--i >= 0) {
		device_destroy(sb_class, sb_devt(i));
		cdev_del(&devs[i].cdev);
		kfree(devs[i].buf);
		devs[i].buf = NULL;
	}
	class_destroy(sb_class);
err_unregister:
	unregister_chrdev_region(base_dev, NDEVS);
	return ret;
}

static void __exit sbpipe_exit(void)
{
	int i = NDEVS;

	while (--i >= 0) {
		device_destroy(sb_class, sb_devt(i));
		cdev_del(&devs[i].cdev);
		kfree(devs[i].buf);
		devs[i].buf = NULL;
	}
	class_destroy(sb_class);
	unregister_chrdev_region(base_dev, NDEVS);
	pr_info("sbpipe: unloaded\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Trung Hieu");
MODULE_DESCRIPTION("sbpipe - pipe-like character device driver");
