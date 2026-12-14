/* sbpipe - multi-reader/multi-writer pipe-like character device
 * Developed from simplebuf.c
 */
#include <linux/init.h>
#include <linux/module.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/minmax.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/mutex.h>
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
MODULE_PARM_DESC(capacity, "ring buffer capacity in bytes per device (default 4096)");

static int trace;
module_param(trace, int, 0444);
MODULE_PARM_DESC(trace, "log each callback: 0 = off, 1 = on");

struct sbpipe_dev {
	char *buf;
	size_t capacity;
	size_t head;			/* next byte to read */
	size_t tail;			/* next slot to write */
	size_t count;			/* valid bytes: 0 <= count <= capacity */
	unsigned int readers;
	unsigned int writers;
	struct mutex lock;		/* protects ring buffer and open counts */
	wait_queue_head_t read_q;
	wait_queue_head_t write_q;
	struct cdev cdev;
};

static struct sbpipe_dev devs[NDEVS];	/* one per device: state is not shared */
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

	if (mutex_lock_interruptible(&dev->lock))
		return -ERESTARTSYS;

	if (file->f_mode & FMODE_READ)
		dev->readers++;
	if (file->f_mode & FMODE_WRITE)
		dev->writers++;

	if (trace)
		pr_info("sbpipe: open dev %td (readers=%u, writers=%u)\n",
			dev - devs, dev->readers, dev->writers);

	mutex_unlock(&dev->lock);
	return stream_open(inode, file);
}

static int sbpipe_release(struct inode *inode, struct file *file)
{
	struct sbpipe_dev *dev = file->private_data;

	mutex_lock(&dev->lock);
	if (file->f_mode & FMODE_READ)
		dev->readers--;
	if (file->f_mode & FMODE_WRITE) {
		dev->writers--;
		if (dev->writers == 0)
			wake_up_interruptible_all(&dev->read_q);
	}
	if (trace)
		pr_info("sbpipe: release dev %td (readers=%u, writers=%u)\n",
			dev - devs, dev->readers, dev->writers);
	mutex_unlock(&dev->lock);

	return 0;
}

static ssize_t sbpipe_read(struct file *file, char __user *buf,
			   size_t count, loff_t *ppos)
{
	struct sbpipe_dev *dev = file->private_data;
	DEFINE_WAIT(wait);
	size_t n, first, second;

	if (count == 0)
		return 0;

	if (mutex_lock_interruptible(&dev->lock))
		return -ERESTARTSYS;

	while (dev->count == 0) {
		if (dev->writers == 0) {
			mutex_unlock(&dev->lock);
			return 0;
		}
		if (file->f_flags & O_NONBLOCK) {
			mutex_unlock(&dev->lock);
			return -EAGAIN;
		}

		prepare_to_wait(&dev->read_q, &wait, TASK_INTERRUPTIBLE);
		if (dev->count == 0 && dev->writers > 0 &&
		    !signal_pending(current)) {
			mutex_unlock(&dev->lock);
			schedule();
			finish_wait(&dev->read_q, &wait);
			if (mutex_lock_interruptible(&dev->lock))
				return -ERESTARTSYS;
		} else {
			finish_wait(&dev->read_q, &wait);
		}

		if (signal_pending(current) && dev->count == 0 &&
		    dev->writers > 0) {
			mutex_unlock(&dev->lock);
			return -ERESTARTSYS;
		}
	}

	n = min_t(size_t, count, dev->count);
	first = min_t(size_t, n, dev->capacity - dev->head);
	second = n - first;

	/* Copy before advancing head/count so -EFAULT leaves buffer intact */
	if (copy_to_user(buf, dev->buf + dev->head, first) ||
	    (second > 0 && copy_to_user(buf + first, dev->buf, second))) {
		mutex_unlock(&dev->lock);
		return -EFAULT;
	}

	dev->head = (dev->head + n) % dev->capacity;
	dev->count -= n;

	if (trace)
		pr_info("sbpipe: read %zu bytes from dev %td (count=%zu)\n",
			n, dev - devs, dev->count);

	wake_up_interruptible_all(&dev->write_q);
	mutex_unlock(&dev->lock);
	return n;
}

static ssize_t sbpipe_write(struct file *file, const char __user *buf,
			    size_t count, loff_t *ppos)
{
	struct sbpipe_dev *dev = file->private_data;
	DEFINE_WAIT(wait);
	size_t need, avail, n, first, second;

	if (count == 0)
		return 0;

	if (mutex_lock_interruptible(&dev->lock))
		return -ERESTARTSYS;

	/* Atomic write guarantee for <= 64 bytes when capacity allows */
	need = (count <= SBPIPE_ATOMIC_MAX && count <= dev->capacity) ? count : 1;

	while (dev->capacity - dev->count < need) {
		if (file->f_flags & O_NONBLOCK) {
			mutex_unlock(&dev->lock);
			return -EAGAIN;
		}

		prepare_to_wait(&dev->write_q, &wait, TASK_INTERRUPTIBLE);
		if ((dev->capacity - dev->count < need) &&
		    !signal_pending(current)) {
			mutex_unlock(&dev->lock);
			schedule();
			finish_wait(&dev->write_q, &wait);
			if (mutex_lock_interruptible(&dev->lock))
				return -ERESTARTSYS;
		} else {
			finish_wait(&dev->write_q, &wait);
		}

		if (signal_pending(current) &&
		    (dev->capacity - dev->count < need)) {
			mutex_unlock(&dev->lock);
			return -ERESTARTSYS;
		}
	}

	avail = dev->capacity - dev->count;
	n = min_t(size_t, count, avail);
	first = min_t(size_t, n, dev->capacity - dev->tail);
	second = n - first;

	/* Copy into unused tail slots before advancing tail/count on success */
	if (copy_from_user(dev->buf + dev->tail, buf, first) ||
	    (second > 0 && copy_from_user(dev->buf, buf + first, second))) {
		mutex_unlock(&dev->lock);
		return -EFAULT;
	}

	dev->tail = (dev->tail + n) % dev->capacity;
	dev->count += n;

	if (trace)
		pr_info("sbpipe: write %zu bytes to dev %td (count=%zu)\n",
			n, dev - devs, dev->count);

	wake_up_interruptible_all(&dev->read_q);
	mutex_unlock(&dev->lock);
	return n;
}

static __poll_t sbpipe_poll(struct file *file, poll_table *wait)
{
	struct sbpipe_dev *dev = file->private_data;
	__poll_t mask = 0;

	poll_wait(file, &dev->read_q, wait);
	poll_wait(file, &dev->write_q, wait);

	mutex_lock(&dev->lock);
	if (dev->count > 0)
		mask |= EPOLLIN | EPOLLRDNORM;
	if (dev->count < dev->capacity)
		mask |= EPOLLOUT | EPOLLWRNORM;
	mutex_unlock(&dev->lock);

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

	if (capacity <= 0) {
		pr_err("sbpipe: capacity must be > 0, got %d\n", capacity);
		return -EINVAL;
	}
	if (trace != 0 && trace != 1) {
		pr_err("sbpipe: trace must be 0 or 1, got %d\n", trace);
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
		devs[i].buf = kvzalloc(capacity, GFP_KERNEL);
		if (!devs[i].buf) {
			ret = -ENOMEM;
			goto err_devices;
		}
		devs[i].capacity = capacity;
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
			goto err_free_buf;

		d = device_create(sb_class, NULL, sb_devt(i), NULL, "sbpipe%d", i);
		if (IS_ERR(d)) {
			ret = PTR_ERR(d);
			goto err_cdev;
		}
	}

	pr_info("sbpipe: loaded %d devices at %u:%u (capacity=%d, trace=%d)\n",
		NDEVS, MAJOR(base_dev), MINOR(base_dev), capacity, trace);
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
	pr_info("sbpipe: unloaded\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("sbpipe: multi-reader/multi-writer pipe character device");
