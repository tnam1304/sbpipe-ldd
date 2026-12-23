#include <linux/module.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/sched/signal.h>
#include <linux/moduleparam.h>
#include <linux/minmax.h>

#define DRIVER_NAME "sbpipe"
#define NUM_DEVICES 2
#define ATOMIC_WRITE_MAX 64

static int capacity = 4096;
module_param(capacity, int, 0444);
MODULE_PARM_DESC(capacity, "Ring buffer capacity in bytes (default: 4096)");

struct sbpipe_dev {
    char *buf;
    size_t cap;
    size_t head;
    size_t tail;
    size_t count;
    int writers;
    struct mutex lock;
    wait_queue_head_t read_wq;
    wait_queue_head_t write_wq;
    struct cdev cdev;
};

static dev_t sbpipe_devno;
static struct class *sbpipe_class;
static struct sbpipe_dev sbpipe_devs[NUM_DEVICES];

static int sbpipe_open(struct inode *inode, struct file *filp)
{
    struct sbpipe_dev *dev = container_of(inode->i_cdev, struct sbpipe_dev, cdev);

    filp->private_data = dev;
    if (filp->f_mode & FMODE_WRITE) {
        mutex_lock(&dev->lock);
        dev->writers++;
        mutex_unlock(&dev->lock);
    }
    return stream_open(inode, filp);
}

static int sbpipe_release(struct inode *inode, struct file *filp)
{
    struct sbpipe_dev *dev = filp->private_data;

    if (filp->f_mode & FMODE_WRITE) {
        mutex_lock(&dev->lock);
        dev->writers--;
        if (dev->writers == 0)
            wake_up_interruptible_all(&dev->read_wq);
        mutex_unlock(&dev->lock);
    }
    return 0;
}

static ssize_t sbpipe_read(struct file *filp, char __user *ubuf,
                           size_t len, loff_t *ppos)
{
    struct sbpipe_dev *dev = filp->private_data;
    size_t to_read, first, second;
    char *kbuf;
    int ret = 0;

    if (len == 0)
        return 0;

    mutex_lock(&dev->lock);
    while (dev->count == 0) {
        if (dev->writers == 0) {
            mutex_unlock(&dev->lock);
            return 0; /* EOF */
        }
        if (filp->f_flags & O_NONBLOCK) {
            mutex_unlock(&dev->lock);
            return -EAGAIN;
        }
        mutex_unlock(&dev->lock);
        ret = wait_event_interruptible(dev->read_wq,
                READ_ONCE(dev->count) > 0 || READ_ONCE(dev->writers) == 0);
        if (ret)
            return -ERESTARTSYS;
        mutex_lock(&dev->lock);
    }

    to_read = min(len, dev->count);
    kbuf = kmalloc(to_read, GFP_KERNEL);
    if (!kbuf) {
        mutex_unlock(&dev->lock);
        return -ENOMEM;
    }

    first = min(to_read, dev->cap - dev->tail);
    memcpy(kbuf, dev->buf + dev->tail, first);
    second = to_read - first;
    if (second > 0)
        memcpy(kbuf + first, dev->buf, second);

    if (copy_to_user(ubuf, kbuf, to_read)) {
        kfree(kbuf);
        mutex_unlock(&dev->lock);
        return -EFAULT; /* buffer state unchanged */
    }
    kfree(kbuf);

    dev->tail = (dev->tail + to_read) % dev->cap;
    dev->count -= to_read;
    mutex_unlock(&dev->lock);

    wake_up_interruptible_all(&dev->write_wq);
    return (ssize_t)to_read;
}

static ssize_t sbpipe_write(struct file *filp, const char __user *ubuf,
                            size_t len, loff_t *ppos)
{
    struct sbpipe_dev *dev = filp->private_data;
    size_t need, to_write, first, second;
    char *kbuf;
    int ret = 0;

    if (len == 0)
        return 0;

    need = (len <= ATOMIC_WRITE_MAX && len <= dev->cap) ? len : 1;

    /* Copy from user into temp buffer first so -EFAULT leaves ring buffer intact */
    kbuf = kmalloc(min(len, dev->cap), GFP_KERNEL);
    if (!kbuf)
        return -ENOMEM;

    mutex_lock(&dev->lock);
    while ((dev->cap - dev->count) < need) {
        if (filp->f_flags & O_NONBLOCK) {
            mutex_unlock(&dev->lock);
            kfree(kbuf);
            return -EAGAIN;
        }
        mutex_unlock(&dev->lock);
        ret = wait_event_interruptible(dev->write_wq,
                (dev->cap - READ_ONCE(dev->count)) >= need);
        if (ret) {
            kfree(kbuf);
            return -ERESTARTSYS;
        }
        mutex_lock(&dev->lock);
    }

    to_write = min(len, dev->cap - dev->count);
    if (copy_from_user(kbuf, ubuf, to_write)) {
        mutex_unlock(&dev->lock);
        kfree(kbuf);
        return -EFAULT; /* buffer state unchanged */
    }

    first = min(to_write, dev->cap - dev->head);
    memcpy(dev->buf + dev->head, kbuf, first);
    second = to_write - first;
    if (second > 0)
        memcpy(dev->buf, kbuf + first, second);

    dev->head = (dev->head + to_write) % dev->cap;
    dev->count += to_write;
    mutex_unlock(&dev->lock);

    kfree(kbuf);
    wake_up_interruptible_all(&dev->read_wq);
    return (ssize_t)to_write;
}

static __poll_t sbpipe_poll(struct file *filp, poll_table *wait)
{
    struct sbpipe_dev *dev = filp->private_data;
    __poll_t mask = 0;

    poll_wait(filp, &dev->read_wq, wait);
    poll_wait(filp, &dev->write_wq, wait);

    mutex_lock(&dev->lock);
    if (dev->count > 0)
        mask |= EPOLLIN | EPOLLRDNORM;
    if (dev->count < dev->cap)
        mask |= EPOLLOUT | EPOLLWRNORM;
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
    struct device *device;

    if (capacity <= 0)
        return -EINVAL;

    ret = alloc_chrdev_region(&sbpipe_devno, 0, NUM_DEVICES, DRIVER_NAME);
    if (ret)
        return ret;

    sbpipe_class = class_create(DRIVER_NAME);
    if (IS_ERR(sbpipe_class)) {
        ret = PTR_ERR(sbpipe_class);
        goto err_unregister;
    }

    for (i = 0; i < NUM_DEVICES; i++) {
        sbpipe_devs[i].buf = kzalloc(capacity, GFP_KERNEL);
        if (!sbpipe_devs[i].buf) {
            ret = -ENOMEM;
            goto err_cleanup;
        }
        sbpipe_devs[i].cap = (size_t)capacity;
        sbpipe_devs[i].head = 0;
        sbpipe_devs[i].tail = 0;
        sbpipe_devs[i].count = 0;
        sbpipe_devs[i].writers = 0;
        mutex_init(&sbpipe_devs[i].lock);
        init_waitqueue_head(&sbpipe_devs[i].read_wq);
        init_waitqueue_head(&sbpipe_devs[i].write_wq);

        cdev_init(&sbpipe_devs[i].cdev, &sbpipe_fops);
        sbpipe_devs[i].cdev.owner = THIS_MODULE;
        ret = cdev_add(&sbpipe_devs[i].cdev, MKDEV(MAJOR(sbpipe_devno), i), 1);
        if (ret) {
            kfree(sbpipe_devs[i].buf);
            goto err_cleanup;
        }

        device = device_create(sbpipe_class, NULL, MKDEV(MAJOR(sbpipe_devno), i),
                               NULL, "sbpipe%d", i);
        if (IS_ERR(device)) {
            ret = PTR_ERR(device);
            cdev_del(&sbpipe_devs[i].cdev);
            kfree(sbpipe_devs[i].buf);
            goto err_cleanup;
        }
    }

    pr_info("sbpipe: loaded (major=%d, capacity=%d)\n", MAJOR(sbpipe_devno), capacity);
    return 0;

err_cleanup:
    while (--i >= 0) {
        device_destroy(sbpipe_class, MKDEV(MAJOR(sbpipe_devno), i));
        cdev_del(&sbpipe_devs[i].cdev);
        kfree(sbpipe_devs[i].buf);
    }
    class_destroy(sbpipe_class);
err_unregister:
    unregister_chrdev_region(sbpipe_devno, NUM_DEVICES);
    return ret;
}

static void __exit sbpipe_exit(void)
{
    int i;

    for (i = 0; i < NUM_DEVICES; i++) {
        device_destroy(sbpipe_class, MKDEV(MAJOR(sbpipe_devno), i));
        cdev_del(&sbpipe_devs[i].cdev);
        kfree(sbpipe_devs[i].buf);
    }
    class_destroy(sbpipe_class);
    unregister_chrdev_region(sbpipe_devno, NUM_DEVICES);
    pr_info("sbpipe: unloaded\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Student");
MODULE_DESCRIPTION("sbpipe character device driver with ring buffer");
