// SPDX-License-Identifier: GPL-2.0
#include <linux/cdev.h>
#include <linux/compiler.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/wait.h>

#define SBPIPE_NUM_DEVS     2
#define SBPIPE_ATOMIC_WRITE 64
#define SBPIPE_DEFAULT_CAP  4096
#define SBPIPE_MAX_CAP      (4U * 1024U * 1024U)

static unsigned int capacity = SBPIPE_DEFAULT_CAP;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "Ring buffer capacity per device in bytes (default 4096, min 64)");

struct sbpipe_device {
	struct cdev cdev;
	dev_t devt;
	struct device *device;
	char *buffer;
	size_t capacity;
	size_t head;              /* chi so byte tiep theo se doc */
	size_t tail;              /* chi so byte tiep theo se ghi */
	size_t count;             /* so byte dang co trong buffer */
	unsigned int writers;     /* so phien mo co quyen ghi */
	struct mutex lock;
	wait_queue_head_t read_queue;
	wait_queue_head_t write_queue;
};

static dev_t sbpipe_devt;
static struct class *sbpipe_class;
static struct sbpipe_device sbpipe_devs[SBPIPE_NUM_DEVS];

static int sbpipe_open(struct inode *inode, struct file *filp)
{
	struct sbpipe_device *dev;
	int ret;

	dev = container_of(inode->i_cdev, struct sbpipe_device, cdev);

	ret = stream_open(inode, filp);
	if (ret)
		return ret;

	filp->private_data = dev;

	if (mutex_lock_interruptible(&dev->lock))
		return -ERESTARTSYS;

	if (filp->f_mode & FMODE_WRITE)
		WRITE_ONCE(dev->writers, dev->writers + 1);

	mutex_unlock(&dev->lock);

	pr_info("sbpipe: opened minor=%u\n", MINOR(dev->devt));
	return 0;
}

static int sbpipe_release(struct inode *inode, struct file *filp)
{
	struct sbpipe_device *dev = filp->private_data;
	bool notify_eof = false;

	mutex_lock(&dev->lock);
	if (filp->f_mode & FMODE_WRITE) {
		unsigned int w = dev->writers - 1;

		WRITE_ONCE(dev->writers, w);
		if (w == 0)
			notify_eof = true;
	}
	mutex_unlock(&dev->lock);

	if (notify_eof) {
		smp_mb();
		wake_up_interruptible_all(&dev->read_queue);
	}

	pr_info("sbpipe: released minor=%u\n", MINOR(dev->devt));
	return 0;
}

static ssize_t sbpipe_read(struct file *filp, char __user *ubuf,
			   size_t len, loff_t *ppos)
{
	struct sbpipe_device *dev = filp->private_data;
	size_t to_read, first, second;
	int ret;

	if (len == 0)
		return 0;

	for (;;) {
		if (mutex_lock_interruptible(&dev->lock))
			return -ERESTARTSYS;

		if (dev->count > 0)
			break;

		if (dev->writers == 0) {
			mutex_unlock(&dev->lock);
			return 0;
		}

		if (filp->f_flags & O_NONBLOCK) {
			mutex_unlock(&dev->lock);
			return -EAGAIN;
		}

#ifndef SBPIPE_BAD_LOCK
		mutex_unlock(&dev->lock);
#endif

		ret = wait_event_interruptible(dev->read_queue,
					       READ_ONCE(dev->count) > 0 ||
					       READ_ONCE(dev->writers) == 0);

#ifdef SBPIPE_BAD_LOCK
		mutex_unlock(&dev->lock);
#endif

		if (ret)
			return ret;
	}

	to_read = min_t(size_t, len, dev->count);
	first = min_t(size_t, to_read, dev->capacity - dev->head);
	second = to_read - first;

	if (copy_to_user(ubuf, dev->buffer + dev->head, first) ||
	    (second > 0 && copy_to_user(ubuf + first, dev->buffer, second))) {
		mutex_unlock(&dev->lock);
		return -EFAULT;
	}

	dev->head = (dev->head + to_read) % dev->capacity;
	WRITE_ONCE(dev->count, dev->count - to_read);
	mutex_unlock(&dev->lock);

	smp_mb();
	wake_up_interruptible_all(&dev->write_queue);

	return (ssize_t)to_read;
}

static ssize_t sbpipe_write(struct file *filp, const char __user *ubuf,
			    size_t len, loff_t *ppos)
{
	struct sbpipe_device *dev = filp->private_data;
	size_t needed, free_space, to_write, first, second;
	int ret;

	if (len == 0)
		return 0;

	needed = (len <= SBPIPE_ATOMIC_WRITE) ? len : 1;

	for (;;) {
		if (mutex_lock_interruptible(&dev->lock))
			return -ERESTARTSYS;

		free_space = dev->capacity - dev->count;
		if (free_space >= needed)
			break;

		if (filp->f_flags & O_NONBLOCK) {
			mutex_unlock(&dev->lock);
			return -EAGAIN;
		}

		mutex_unlock(&dev->lock);

		ret = wait_event_interruptible(dev->write_queue,
					       (dev->capacity - READ_ONCE(dev->count)) >= needed);
		if (ret)
			return ret;
	}

	to_write = (len <= SBPIPE_ATOMIC_WRITE) ? len : min_t(size_t, len, free_space);
	first = min_t(size_t, to_write, dev->capacity - dev->tail);
	second = to_write - first;

	/* Chi cap nhat tail va count sau khi copy_from_user thanh cong */
	if (copy_from_user(dev->buffer + dev->tail, ubuf, first) ||
	    (second > 0 && copy_from_user(dev->buffer, ubuf + first, second))) {
		mutex_unlock(&dev->lock);
		return -EFAULT;
	}

	dev->tail = (dev->tail + to_write) % dev->capacity;
	WRITE_ONCE(dev->count, dev->count + to_write);
	mutex_unlock(&dev->lock);

	smp_mb();
	wake_up_interruptible_all(&dev->read_queue);

	return (ssize_t)to_write;
}

static __poll_t sbpipe_poll(struct file *filp, poll_table *wait)
{
	struct sbpipe_device *dev = filp->private_data;
	__poll_t mask = 0;

	poll_wait(filp, &dev->read_queue, wait);
	poll_wait(filp, &dev->write_queue, wait);

	mutex_lock(&dev->lock);
	if (dev->count > 0)
		mask |= EPOLLIN | EPOLLRDNORM;
	if (dev->count < dev->capacity)
		mask |= EPOLLOUT | EPOLLWRNORM;
	if (dev->writers == 0 && dev->count == 0)
		mask |= EPOLLHUP;
	mutex_unlock(&dev->lock);

	return mask;
}

static const struct file_operations sbpipe_fops = {
	.owner   = THIS_MODULE,
	.open    = sbpipe_open,
	.release = sbpipe_release,
	.read    = sbpipe_read,
	.write   = sbpipe_write,
	.poll    = sbpipe_poll,
};

static int __init sbpipe_init(void)
{
	int ret, i;

	if (capacity < SBPIPE_ATOMIC_WRITE || capacity > SBPIPE_MAX_CAP) {
		pr_err("sbpipe: invalid capacity=%u (must be %u..%u)\n",
		       capacity, SBPIPE_ATOMIC_WRITE, SBPIPE_MAX_CAP);
		return -EINVAL;
	}

	ret = alloc_chrdev_region(&sbpipe_devt, 0, SBPIPE_NUM_DEVS, "sbpipe");
	if (ret)
		return ret;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
	sbpipe_class = class_create("sbpipe");
#else
	sbpipe_class = class_create(THIS_MODULE, "sbpipe");
#endif
	if (IS_ERR(sbpipe_class)) {
		ret = PTR_ERR(sbpipe_class);
		goto err_unreg;
	}

	for (i = 0; i < SBPIPE_NUM_DEVS; i++) {
		struct sbpipe_device *dev = &sbpipe_devs[i];

		dev->devt = MKDEV(MAJOR(sbpipe_devt), i);
		dev->capacity = capacity;
		dev->head = 0;
		dev->tail = 0;
		dev->count = 0;
		dev->writers = 0;

		dev->buffer = kvzalloc(dev->capacity, GFP_KERNEL);
		if (!dev->buffer) {
			ret = -ENOMEM;
			goto err_cleanup;
		}

		mutex_init(&dev->lock);
		init_waitqueue_head(&dev->read_queue);
		init_waitqueue_head(&dev->write_queue);

		cdev_init(&dev->cdev, &sbpipe_fops);
		dev->cdev.owner = THIS_MODULE;

		ret = cdev_add(&dev->cdev, dev->devt, 1);
		if (ret) {
			kvfree(dev->buffer);
			dev->buffer = NULL;
			goto err_cleanup;
		}

		dev->device = device_create(sbpipe_class, NULL, dev->devt,
					    NULL, "sbpipe%d", i);
		if (IS_ERR(dev->device)) {
			ret = PTR_ERR(dev->device);
			cdev_del(&dev->cdev);
			kvfree(dev->buffer);
			dev->buffer = NULL;
			goto err_cleanup;
		}

		pr_info("sbpipe: registered sbpipe%d (major=%d, minor=%d)\n",
			i, MAJOR(sbpipe_devt), i);
	}

	return 0;

err_cleanup:
	while (--i >= 0) {
		device_destroy(sbpipe_class, sbpipe_devs[i].devt);
		cdev_del(&sbpipe_devs[i].cdev);
		kvfree(sbpipe_devs[i].buffer);
		sbpipe_devs[i].buffer = NULL;
	}
	class_destroy(sbpipe_class);
err_unreg:
	unregister_chrdev_region(sbpipe_devt, SBPIPE_NUM_DEVS);
	return ret;
}

static void __exit sbpipe_exit(void)
{
	int i;

	for (i = 0; i < SBPIPE_NUM_DEVS; i++) {
		device_destroy(sbpipe_class, sbpipe_devs[i].devt);
		cdev_del(&sbpipe_devs[i].cdev);
		kvfree(sbpipe_devs[i].buffer);
		sbpipe_devs[i].buffer = NULL;
	}
	class_destroy(sbpipe_class);
	unregister_chrdev_region(sbpipe_devt, SBPIPE_NUM_DEVS);
	pr_info("sbpipe: unregistered\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Vo Viet Hoang");
MODULE_DESCRIPTION("Multi-device pipe-like character device driver (sbpipe)");
