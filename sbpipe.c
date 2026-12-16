// SPDX-License-Identifier: GPL-2.0
/*
 * sbpipe - character device hoat dong nhu pipe (phat trien tu simplebuf)
 *
 *   /dev/sbpipe0, /dev/sbpipe1 : moi thiet bi co ring buffer, mutex va
 *   wait queue rieng.  Thiet bi la stream (stream_open -> lseek = ESPIPE).
 *
 * Co hai phien ban LOI de kiem chung bo test (chi dung khi bien dich voi
 * -DSBPIPE_BUG_NOLOCK hoac -DSBPIPE_BUG_SLEEP_LOCK, xem Makefile).
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/uaccess.h>
#include <linux/minmax.h>
#include <linux/compiler.h>
#include <linux/delay.h>
#include <linux/version.h>

#define SBPIPE_NDEV       2
#define SBPIPE_ATOMIC_MAX 64U          /* write() <= 64 byte: nguyen khoi */
#define SBPIPE_MIN_CAP    64U
#define SBPIPE_MAX_CAP    (1U << 20)

static unsigned int capacity = 4096;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "Dung luong ring buffer moi thiet bi (64..1048576 byte, mac dinh 4096)");

struct sbpipe_dev {
	struct mutex lock;        /* bao ve head, count, writers, readers, buf */
	wait_queue_head_t rq;     /* reader cho du lieu */
	wait_queue_head_t wq;     /* writer cho cho trong */
	u8 *buf;
	size_t cap;
	size_t head;              /* chi so byte cu nhat */
	size_t count;             /* so byte dang luu: 0 <= count <= cap */
	unsigned int writers;     /* so file mo voi FMODE_WRITE */
	unsigned int readers;     /* so file mo voi FMODE_READ */
	struct cdev cdev;
	struct device *device;
};

static struct sbpipe_dev sbpipe_devs[SBPIPE_NDEV];
static dev_t sbpipe_devt;

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 2, 0)
static char *sbpipe_devnode(struct device *dev __maybe_unused, umode_t *mode)
#else
static char *sbpipe_devnode(const struct device *dev __maybe_unused, umode_t *mode)
#endif
{
	if (mode)
		*mode = 0666;
	return NULL;
}

static struct class sbpipe_class = {
	.name    = "sbpipe",
	.devnode = sbpipe_devnode,
};

/* ---- lock: phien ban dung va hai phien ban loi co chu y ---- */
#ifdef SBPIPE_BUG_NOLOCK
#define sb_lock(d)        (0)
#define sb_lock_noint(d)  do { } while (0)
#define sb_unlock(d)      do { } while (0)
#else
#define sb_lock(d)        mutex_lock_interruptible(&(d)->lock)
#define sb_lock_noint(d)  mutex_lock(&(d)->lock)
#define sb_unlock(d)      mutex_unlock(&(d)->lock)
#endif

/*
 * count luon <= cap khi giu lock dung; min() chi la lop phong ve de
 * phien ban loi khong lam hong bo nho kernel.
 */
static inline size_t sb_count(struct sbpipe_dev *d)
{
	return min_t(size_t, READ_ONCE(d->count), d->cap);
}

/* Dieu kien danh thuc: doc bang READ_ONCE, khong can lock. */
static inline bool sb_readable(struct sbpipe_dev *d)
{
	return sb_count(d) > 0 || READ_ONCE(d->writers) == 0;
}

static inline bool sb_writable(struct sbpipe_dev *d, size_t need)
{
	return d->cap - sb_count(d) >= need;
}

/*
 * Cho den khi doc/ghi duoc.  Vao: dang giu lock.  Ra: 0 va dang giu lock
 * (de nguoi goi kiem tra lai dieu kien), hoac -ERESTARTSYS va KHONG giu lock.
 *
 * Phien ban dung: nha lock truoc khi ngu (khong ngu khi giu lock).
 * Phien ban loi SBPIPE_BUG_SLEEP_LOCK: ngu KHI DANG GIU mutex.  De may khong
 * bi treo vinh vien (close() dung mutex_lock khong ngat duoc), thoi gian ngu
 * duoc gioi han 3 giay roi nha lock 1 ms cho nguoi khac.
 */
#ifdef SBPIPE_BUG_SLEEP_LOCK
#define SB_WAIT(d, wqh, cond)                                              \
({                                                                         \
	long __r = wait_event_interruptible_timeout((wqh), (cond), 3 * HZ);   \
	int __ret = 0;                                                     \
	sb_unlock(d);                                                      \
	if (__r < 0) {                                                     \
		__ret = -ERESTARTSYS;                                      \
	} else {                                                           \
		msleep(1);                                                 \
		if (sb_lock(d))                                            \
			__ret = -ERESTARTSYS;                              \
	}                                                                  \
	__ret;                                                             \
})
#else
#define SB_WAIT(d, wqh, cond)                                              \
({                                                                         \
	int __ret = 0;                                                     \
	sb_unlock(d);                      /* khong ngu khi giu lock */   \
	if (wait_event_interruptible((wqh), (cond)))                       \
		__ret = -ERESTARTSYS;                                      \
	else if (sb_lock(d))               /* kiem tra lai dieu kien */   \
		__ret = -ERESTARTSYS;                                      \
	__ret;                                                             \
})
#endif

static int sbpipe_wait_readable(struct sbpipe_dev *d)
{
	return SB_WAIT(d, d->rq, sb_readable(d));
}

static int sbpipe_wait_writable(struct sbpipe_dev *d, size_t need)
{
	return SB_WAIT(d, d->wq, sb_writable(d, need));
}

static int sbpipe_open(struct inode *inode, struct file *file)
{
	struct sbpipe_dev *d = container_of(inode->i_cdev, struct sbpipe_dev, cdev);

	stream_open(inode, file);          /* lseek/pread -> ESPIPE */
	file->private_data = d;

	sb_lock_noint(d);
	if (file->f_mode & FMODE_WRITE)
		WRITE_ONCE(d->writers, d->writers + 1);
	if (file->f_mode & FMODE_READ)
		WRITE_ONCE(d->readers, d->readers + 1);
	sb_unlock(d);
	return 0;
}

static int sbpipe_release(struct inode *inode __maybe_unused,
			  struct file *file)
{
	struct sbpipe_dev *d = file->private_data;
	bool was_writer = file->f_mode & FMODE_WRITE;

	sb_lock_noint(d);
	if (was_writer)
		WRITE_ONCE(d->writers, d->writers - 1);
	if (file->f_mode & FMODE_READ)
		WRITE_ONCE(d->readers, d->readers - 1);
	if (!d->writers && !d->readers) {  /* dong het: xoa trang thai */
		WRITE_ONCE(d->head, 0);
		WRITE_ONCE(d->count, 0);
	}
	sb_unlock(d);

	if (was_writer)                    /* reader dang ngu phai thay EOF */
		wake_up_interruptible_all(&d->rq);
	return 0;
}

static ssize_t sbpipe_read(struct file *file, char __user *ubuf, size_t len,
			   loff_t *ppos __maybe_unused)
{
	struct sbpipe_dev *d = file->private_data;
	size_t n, first;

	if (len == 0)
		return 0;
	if (sb_lock(d))
		return -ERESTARTSYS;

	while (sb_count(d) == 0) {
		if (!d->writers) {         /* het file */
			sb_unlock(d);
			return 0;
		}
		if (file->f_flags & O_NONBLOCK) {
			sb_unlock(d);
			return -EAGAIN;
		}
		if (sbpipe_wait_readable(d))
			return -ERESTARTSYS;   /* khong giu lock */
	}

	n = min_t(size_t, len, sb_count(d));
	first = min_t(size_t, n, d->cap - d->head);
	if (copy_to_user(ubuf, d->buf + d->head, first) ||
	    (n > first && copy_to_user(ubuf + first, d->buf, n - first))) {
		sb_unlock(d);              /* khong tieu thu byte nao */
		return -EFAULT;
	}
	WRITE_ONCE(d->head, (d->head + n) % d->cap);
	WRITE_ONCE(d->count, sb_count(d) - n);
	sb_unlock(d);

	wake_up_interruptible(&d->wq);     /* da co cho trong */
	return n;
}

static ssize_t sbpipe_write(struct file *file, const char __user *ubuf,
			    size_t len, loff_t *ppos __maybe_unused)
{
	struct sbpipe_dev *d = file->private_data;
	size_t need, n, tail, first;

	if (len == 0)
		return 0;
	/* <= 64 byte: phai luu tron ven; > 64 byte: chi can 1 byte trong */
	need = len <= SBPIPE_ATOMIC_MAX ? len : 1;

	if (sb_lock(d))
		return -ERESTARTSYS;

	while (d->cap - sb_count(d) < need) {
		if (file->f_flags & O_NONBLOCK) {
			sb_unlock(d);
			return -EAGAIN;
		}
		if (sbpipe_wait_writable(d, need))
			return -ERESTARTSYS;
	}

	n = min_t(size_t, len, d->cap - sb_count(d));
	tail = (d->head + sb_count(d)) % d->cap;
	first = min_t(size_t, n, d->cap - tail);
	if (copy_from_user(d->buf + tail, ubuf, first) ||
	    (n > first && copy_from_user(d->buf, ubuf + first, n - first))) {
		sb_unlock(d);              /* count khong doi: byte rac vo hinh */
		return -EFAULT;
	}
	WRITE_ONCE(d->count, sb_count(d) + n);
	sb_unlock(d);

	wake_up_interruptible(&d->rq);     /* da co du lieu */
	return n;
}

static __poll_t sbpipe_poll(struct file *file, poll_table *wait)
{
	struct sbpipe_dev *d = file->private_data;
	__poll_t mask = 0;
	size_t c;

	poll_wait(file, &d->rq, wait);     /* dang ky truoc khi doc trang thai */
	poll_wait(file, &d->wq, wait);

	c = sb_count(d);
	if (c > 0)
		mask |= EPOLLIN | EPOLLRDNORM;
	else if (!READ_ONCE(d->writers))
		mask |= EPOLLHUP;          /* read() se tra 0 */
	if (c < d->cap)
		mask |= EPOLLOUT | EPOLLWRNORM;
	return mask;
}

static const struct file_operations sbpipe_fops = {
	.owner   = THIS_MODULE,            /* rmmod bi tu choi khi con file mo */
	.open    = sbpipe_open,
	.release = sbpipe_release,
	.read    = sbpipe_read,
	.write   = sbpipe_write,
	.poll    = sbpipe_poll,
};

static void sbpipe_destroy(int upto)
{
	int i;

	for (i = upto - 1; i >= 0; i--) {
		struct sbpipe_dev *d = &sbpipe_devs[i];

		device_destroy(&sbpipe_class, MKDEV(MAJOR(sbpipe_devt), i));
		cdev_del(&d->cdev);
		kfree(d->buf);
		d->buf = NULL;
	}
}

static int __init sbpipe_init(void)
{
	int i, ret;

	if (capacity < SBPIPE_MIN_CAP || capacity > SBPIPE_MAX_CAP) {
		pr_err("sbpipe: capacity %u ngoai khoang [%u, %u]\n",
		       capacity, SBPIPE_MIN_CAP, SBPIPE_MAX_CAP);
		return -EINVAL;
	}

	ret = alloc_chrdev_region(&sbpipe_devt, 0, SBPIPE_NDEV, "sbpipe");
	if (ret)
		return ret;

	ret = class_register(&sbpipe_class);
	if (ret)
		goto err_region;

	for (i = 0; i < SBPIPE_NDEV; i++) {
		struct sbpipe_dev *d = &sbpipe_devs[i];

		mutex_init(&d->lock);
		init_waitqueue_head(&d->rq);
		init_waitqueue_head(&d->wq);
		d->cap = capacity;
		d->head = d->count = 0;
		d->writers = d->readers = 0;
		d->buf = kzalloc(d->cap, GFP_KERNEL);
		if (!d->buf) {
			ret = -ENOMEM;
			goto err_dev;
		}
		cdev_init(&d->cdev, &sbpipe_fops);
		d->cdev.owner = THIS_MODULE;
		ret = cdev_add(&d->cdev, MKDEV(MAJOR(sbpipe_devt), i), 1);
		if (ret) {
			kfree(d->buf);
			d->buf = NULL;
			goto err_dev;
		}
		d->device = device_create(&sbpipe_class, NULL,
					  MKDEV(MAJOR(sbpipe_devt), i), d,
					  "sbpipe%d", i);
		if (IS_ERR(d->device)) {
			ret = PTR_ERR(d->device);
			cdev_del(&d->cdev);
			kfree(d->buf);
			d->buf = NULL;
			goto err_dev;
		}
	}
	pr_info("sbpipe: major %d, %u thiet bi, capacity %u byte\n",
		MAJOR(sbpipe_devt), SBPIPE_NDEV, capacity);
	return 0;

err_dev:
	sbpipe_destroy(i);
	class_unregister(&sbpipe_class);
err_region:
	unregister_chrdev_region(sbpipe_devt, SBPIPE_NDEV);
	return ret;
}

static void __exit sbpipe_exit(void)
{
	sbpipe_destroy(SBPIPE_NDEV);
	class_unregister(&sbpipe_class);
	unregister_chrdev_region(sbpipe_devt, SBPIPE_NDEV);
	pr_info("sbpipe: da go module\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("sbpipe: character device kieu pipe (ring buffer + wait queue)");
