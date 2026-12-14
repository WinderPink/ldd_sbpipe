/* sbpipe_buggy - Fault-injection version of sbpipe with locking omitted
 * Used ONLY to verify that the test suite detects concurrency bugs.
 */
#include <linux/init.h>
#include <linux/module.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/minmax.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/mm.h>

#define DEFAULT_CAPACITY	4096
#define NDEVS			2
#define SBPIPE_ATOMIC_MAX	64

static int capacity = DEFAULT_CAPACITY;
module_param(capacity, int, 0444);

struct sbpipe_dev {
	char *buf;
	size_t capacity;
	size_t head;
	size_t tail;
	size_t count;
	unsigned int readers;
	unsigned int writers;
	wait_queue_head_t read_q;
	wait_queue_head_t write_q;
	struct cdev cdev;
};

static struct sbpipe_dev devs[NDEVS];
static dev_t base_dev;
static struct class *sb_class;

static dev_t sb_devt(int i)
{
	return MKDEV(MAJOR(base_dev), MINOR(base_dev) + i);
}

static int sbpipe_open(struct inode *inode, struct file *file)
{
	struct sbpipe_dev *dev =
		container_of(inode->i_cdev, struct sbpipe_dev, cdev);

	file->private_data = dev;
	if (file->f_mode & FMODE_READ)
		dev->readers++;
	if (file->f_mode & FMODE_WRITE)
		dev->writers++;

	return stream_open(inode, file);
}

static int sbpipe_release(struct inode *inode, struct file *file)
{
	struct sbpipe_dev *dev = file->private_data;

	if (file->f_mode & FMODE_READ)
		dev->readers--;
	if (file->f_mode & FMODE_WRITE) {
		dev->writers--;
		if (dev->writers == 0)
			wake_up_interruptible_all(&dev->read_q);
	}
	return 0;
}

/* BUG: No lock protecting head, tail, count, and copy_to_user */
static ssize_t sbpipe_read(struct file *file, char __user *buf,
			   size_t count, loff_t *ppos)
{
	struct sbpipe_dev *dev = file->private_data;
	size_t n, first, second, head, count_snap;

	if (count == 0)
		return 0;

	while (dev->count == 0) {
		if (dev->writers == 0)
			return 0;
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		if (wait_event_interruptible(dev->read_q,
				dev->count > 0 || dev->writers == 0))
			return -ERESTARTSYS;
	}

	head = READ_ONCE(dev->head);
	count_snap = READ_ONCE(dev->count);
	if (head >= dev->capacity)
		head %= dev->capacity;
	if (count_snap > dev->capacity)
		count_snap = dev->capacity;

	n = min_t(size_t, count, count_snap);
	first = min_t(size_t, n, dev->capacity - head);
	second = n - first;

	if (copy_to_user(buf, dev->buf + head, first) ||
	    (second > 0 && copy_to_user(buf + first, dev->buf, second)))
		return -EFAULT;

	dev->head = (head + n) % dev->capacity;
	dev->count -= n;
	wake_up_interruptible_all(&dev->write_q);
	return n;
}

/* BUG: No lock protecting tail, count, and atomic <= 64 byte writes */
static ssize_t sbpipe_write(struct file *file, const char __user *buf,
			    size_t count, loff_t *ppos)
{
	struct sbpipe_dev *dev = file->private_data;
	size_t need, avail, n, first, second, tail, count_snap;

	if (count == 0)
		return 0;

	need = (count <= SBPIPE_ATOMIC_MAX && count <= dev->capacity) ? count : 1;

	while (dev->capacity - dev->count < need) {
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		if (wait_event_interruptible(dev->write_q,
				dev->capacity - dev->count >= need))
			return -ERESTARTSYS;
	}

	tail = READ_ONCE(dev->tail);
	count_snap = READ_ONCE(dev->count);
	if (tail >= dev->capacity)
		tail %= dev->capacity;
	if (count_snap > dev->capacity)
		count_snap = dev->capacity;

	avail = dev->capacity - count_snap;
	n = min_t(size_t, count, avail);
	first = min_t(size_t, n, dev->capacity - tail);
	second = n - first;

	if (copy_from_user(dev->buf + tail, buf, first) ||
	    (second > 0 && copy_from_user(dev->buf, buf + first, second)))
		return -EFAULT;

	dev->tail = (tail + n) % dev->capacity;
	dev->count += n;
	wake_up_interruptible_all(&dev->read_q);
	return n;
}

static __poll_t sbpipe_poll(struct file *file, poll_table *wait)
{
	struct sbpipe_dev *dev = file->private_data;
	__poll_t mask = 0;

	poll_wait(file, &dev->read_q, wait);
	poll_wait(file, &dev->write_q, wait);

	if (dev->count > 0)
		mask |= EPOLLIN | EPOLLRDNORM;
	if (dev->count < dev->capacity)
		mask |= EPOLLOUT | EPOLLWRNORM;

	return mask;
}

static const struct file_operations sbpipe_fops = {
	.owner		= THIS_MODULE,
	.open		= sbpipe_open,
	.release	= sbpipe_release,
	.read		= sbpipe_read,
	.write		= sbpipe_write,
	.poll		= sbpipe_poll,
};

static int __init sbpipe_init(void)
{
	struct device *d;
	int ret, i;

	if (capacity <= 0)
		return -EINVAL;

	ret = alloc_chrdev_region(&base_dev, 0, NDEVS, "sbpipe");
	if (ret)
		return ret;

	sb_class = class_create("sbpipe");
	if (IS_ERR(sb_class)) {
		ret = PTR_ERR(sb_class);
		goto err_unregister;
	}

	for (i = 0; i < NDEVS; i++) {
		devs[i].buf = kvzalloc(capacity, GFP_KERNEL);
		if (!devs[i].buf) {
			ret = -ENOMEM;
			goto err_devices;
		}
		devs[i].capacity = capacity;
		init_waitqueue_head(&devs[i].read_q);
		init_waitqueue_head(&devs[i].write_q);

		cdev_init(&devs[i].cdev, &sbpipe_fops);
		devs[i].cdev.owner = THIS_MODULE;
		ret = cdev_add(&devs[i].cdev, sb_devt(i), 1);
		if (ret)
			goto err_free_buf;

		d = device_create(sb_class, NULL, sb_devt(i), NULL, "sbpipe%d", i);
		if (IS_ERR(d)) {
			ret = PTR_ERR(d);
			goto err_cdev;
		}
	}
	return 0;

err_cdev:
	cdev_del(&devs[i].cdev);
err_free_buf:
	kvfree(devs[i].buf);
err_devices:
	while (--i >= 0) {
		device_destroy(sb_class, sb_devt(i));
		cdev_del(&devs[i].cdev);
		kvfree(devs[i].buf);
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
		kvfree(devs[i].buf);
	}
	class_destroy(sb_class);
	unregister_chrdev_region(base_dev, NDEVS);
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("sbpipe_buggy: fault-injection build without locking");
