#include <linux/module.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/sched/signal.h>
#include <linux/moduleparam.h>
#include <linux/minmax.h>

#define DRIVER_NAME "sbpipe"
#define NUM_DEVICES 2

static int capacity = 4096;
module_param(capacity, int, 0444);

struct sbpipe_dev {
    char *buf;
    size_t cap, head, tail, count;
    int writers;
    wait_queue_head_t read_wq, write_wq;
    struct cdev cdev;
};

static dev_t sbpipe_devno;
static struct class *sbpipe_class;
static struct sbpipe_dev sbpipe_devs[NUM_DEVICES];

static int sbpipe_open(struct inode *inode, struct file *filp)
{
    struct sbpipe_dev *dev = container_of(inode->i_cdev, struct sbpipe_dev, cdev);
    filp->private_data = dev;
    if (filp->f_mode & FMODE_WRITE)
        dev->writers++;
    return stream_open(inode, filp);
}

static int sbpipe_release(struct inode *inode, struct file *filp)
{
    struct sbpipe_dev *dev = filp->private_data;
    if (filp->f_mode & FMODE_WRITE) {
        dev->writers--;
        if (dev->writers == 0)
            wake_up_interruptible(&dev->read_wq);
    }
    return 0;
}

static ssize_t sbpipe_read(struct file *filp, char __user *ubuf, size_t len, loff_t *ppos)
{
    struct sbpipe_dev *dev = filp->private_data;
    size_t to_read, first, second;
    char *kbuf;
    int ret;

    if (len == 0) return 0;
    while (dev->count == 0) {
        if (dev->writers == 0) return 0;
        if (filp->f_flags & O_NONBLOCK) return -EAGAIN;
        ret = wait_event_interruptible(dev->read_wq,
                dev->count > 0 || dev->writers == 0);
        if (ret) return -ERESTARTSYS;
    }

    to_read = min(len, dev->count);
    kbuf = kmalloc(to_read, GFP_KERNEL);
    if (!kbuf) return -ENOMEM;

    first = min(to_read, dev->cap - dev->tail);
    memcpy(kbuf, dev->buf + dev->tail, first);
    second = to_read - first;
    if (second > 0) memcpy(kbuf + first, dev->buf, second);

    if (copy_to_user(ubuf, kbuf, to_read)) {
        kfree(kbuf);
        return -EFAULT;
    }
    kfree(kbuf);

    /* BUG: No lock protecting tail and count update */
    dev->tail = (dev->tail + to_read) % dev->cap;
    dev->count -= to_read;
    wake_up_interruptible(&dev->write_wq);
    return (ssize_t)to_read;
}

static ssize_t sbpipe_write(struct file *filp, const char __user *ubuf, size_t len, loff_t *ppos)
{
    struct sbpipe_dev *dev = filp->private_data;
    size_t to_write, first, second;
    char *kbuf;
    int ret;

    if (len == 0) return 0;
    kbuf = kmalloc(min(len, dev->cap), GFP_KERNEL);
    if (!kbuf) return -ENOMEM;

    while (dev->count >= dev->cap) {
        if (filp->f_flags & O_NONBLOCK) { kfree(kbuf); return -EAGAIN; }
        ret = wait_event_interruptible(dev->write_wq, dev->count < dev->cap);
        if (ret) { kfree(kbuf); return -ERESTARTSYS; }
    }

    /* BUG: No lock protecting head, count, and atomic <=64B writes */
    to_write = min(len, dev->cap - dev->count);
    if (copy_from_user(kbuf, ubuf, to_write)) { kfree(kbuf); return -EFAULT; }

    first = min(to_write, dev->cap - dev->head);
    memcpy(dev->buf + dev->head, kbuf, first);
    second = to_write - first;
    if (second > 0) memcpy(dev->buf, kbuf + first, second);

    dev->head = (dev->head + to_write) % dev->cap;
    dev->count += to_write;
    kfree(kbuf);
    wake_up_interruptible(&dev->read_wq);
    return (ssize_t)to_write;
}

static __poll_t sbpipe_poll(struct file *filp, poll_table *wait)
{
    struct sbpipe_dev *dev = filp->private_data;
    __poll_t mask = 0;
    poll_wait(filp, &dev->read_wq, wait);
    poll_wait(filp, &dev->write_wq, wait);
    if (dev->count > 0) mask |= EPOLLIN | EPOLLRDNORM;
    if (dev->count < dev->cap) mask |= EPOLLOUT | EPOLLWRNORM;
    return mask;
}

static const struct file_operations sbpipe_fops = {
    .owner = THIS_MODULE, .open = sbpipe_open, .release = sbpipe_release,
    .read = sbpipe_read, .write = sbpipe_write, .poll = sbpipe_poll,
};

static int __init sbpipe_init(void)
{
    int ret, i;
    ret = alloc_chrdev_region(&sbpipe_devno, 0, NUM_DEVICES, DRIVER_NAME);
    if (ret) return ret;
    sbpipe_class = class_create(DRIVER_NAME);
    if (IS_ERR(sbpipe_class)) { ret = PTR_ERR(sbpipe_class); goto err_unreg; }
    for (i = 0; i < NUM_DEVICES; i++) {
        sbpipe_devs[i].buf = kzalloc(capacity, GFP_KERNEL);
        sbpipe_devs[i].cap = capacity;
        init_waitqueue_head(&sbpipe_devs[i].read_wq);
        init_waitqueue_head(&sbpipe_devs[i].write_wq);
        cdev_init(&sbpipe_devs[i].cdev, &sbpipe_fops);
        cdev_add(&sbpipe_devs[i].cdev, MKDEV(MAJOR(sbpipe_devno), i), 1);
        device_create(sbpipe_class, NULL, MKDEV(MAJOR(sbpipe_devno), i), NULL, "sbpipe%d", i);
    }
    pr_info("sbpipe_buggy: loaded (NO LOCK)\n");
    return 0;
err_unreg:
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
    pr_info("sbpipe_buggy: unloaded\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);
MODULE_LICENSE("GPL");
