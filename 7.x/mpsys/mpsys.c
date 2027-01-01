// SPDX-License-Identifier: GPL-2.0
/*
 * mpsys_driver.ko
 *
 * /dev/mpsys_data lets libimp processes share one video system. The main
 * process pushes a message to every consumer waiting for its key, each
 * consumer hands it back when done with it, and the main process collects
 * the returned messages.
 *
 * /dev/nna_lock (T40, T41) is what the NNA libraries use to carve blocks out
 * of the nmem= region and to take turns on the accelerator.
 *
 * All ioctl numbers encode a size of 4; the real argument sizes differ.
 */

#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/list.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/sched.h>
#include <linux/semaphore.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/soc/ingenic/rmem.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#define MPSYS_SET_MAIN		_IOWR('D', 1, int)
#define MPSYS_REGISTER		_IOWR('D', 2, int)
#define MPSYS_GET_DATA		_IOWR('D', 3, int)
#define MPSYS_PUSH_DATA		_IOWR('D', 4, int)
#define MPSYS_RELEASE_DATA	_IOWR('D', 5, int)
#define MPSYS_WAIT_RELEASE	_IOWR('D', 6, int)

#define MPSYS_SLOTS		10
/* a consumer that has registered but not asked for a key yet */
#define MPSYS_KEY_NONE		(-1)

struct mpsys_msg {
	s32 key;
	void __user *buf;
	s32 size;
	s32 tgid;	/* of the main process, filled in by GET_DATA */
};

struct mpsys_node {
	struct list_head list;
	pid_t tgid;	/* of the consumer it was pushed to */
	s32 key;
	s32 size;
	u8 data[] __counted_by(size);
};

struct mpsys_slot {
	pid_t tgid;	/* 0: free */
	s32 key;
	bool waiting;	/* asked for a message that has not arrived yet */
	struct file *owner;
	struct completion pushed;
	struct mpsys_node *node;	/* the last one pushed, until returned */
};

/* protects everything below up to the wait queue */
static DEFINE_MUTEX(data_lock);
static struct mpsys_slot slots[MPSYS_SLOTS];
static LIST_HEAD(pushed_list);		/* held by consumers, oldest first */
static LIST_HEAD(returned_list);	/* for the main process, newest first */
static struct file *main_file;
static pid_t main_tgid;
static unsigned int data_users;
static DECLARE_WAIT_QUEUE_HEAD(returned_wait);

static struct mpsys_slot *slot_find(pid_t tgid, s32 key)
{
	int i;

	for (i = 0; i < MPSYS_SLOTS; i++)
		if (slots[i].tgid == tgid && (!tgid || slots[i].key == key))
			return &slots[i];
	return NULL;
}

static struct mpsys_slot *slot_claim(struct file *file, s32 key)
{
	struct mpsys_slot *s = slot_find(0, 0);

	if (!s)
		return NULL;
	s->tgid = task_tgid_nr(current);
	s->key = key;
	s->owner = file;
	s->waiting = false;
	s->node = NULL;
	reinit_completion(&s->pushed);
	return s;
}

static void node_forget(struct mpsys_node *node)
{
	int i;

	for (i = 0; i < MPSYS_SLOTS; i++)
		if (slots[i].node == node)
			slots[i].node = NULL;
}

static void node_return(struct mpsys_node *node)
{
	node_forget(node);
	list_move(&node->list, &returned_list);
	wake_up_interruptible(&returned_wait);
}

static void node_list_free(struct list_head *head)
{
	struct mpsys_node *node, *tmp;

	list_for_each_entry_safe(node, tmp, head, list) {
		node_forget(node);
		list_del(&node->list);
		kfree(node);
	}
}

static long data_register(struct file *file)
{
	guard(mutex)(&data_lock);

	if (slot_claim(file, MPSYS_KEY_NONE))
		return 0;
	pr_err_ratelimited("mpsys: no free process slot\n");
	return -EINVAL;
}

static long data_get(struct file *file, struct mpsys_msg __user *umsg)
{
	pid_t tgid = task_tgid_nr(current);
	struct mpsys_slot *s;
	struct mpsys_msg msg;

	if (copy_from_user(&msg, umsg, sizeof(msg)))
		return -EFAULT;

	scoped_guard(mutex, &data_lock) {
		s = slot_find(tgid, msg.key);
		if (!s) {
			s = slot_find(tgid, MPSYS_KEY_NONE);
			if (s)
				s->key = msg.key;
			else
				s = slot_claim(file, msg.key);
		}
		if (!s) {
			pr_err_ratelimited("mpsys: no free process slot\n");
			return -EINVAL;
		}
		s->owner = file;
		/* not if it arrived between a signal and this restart */
		s->waiting = !completion_done(&s->pushed);
	}

	/* a signal leaves the slot waiting: the restarted call finds the message */
	if (wait_for_completion_interruptible(&s->pushed))
		return -ERESTARTSYS;

	guard(mutex)(&data_lock);

	msg.tgid = main_tgid;
	if (copy_to_user(umsg, &msg, sizeof(msg)))
		return -EFAULT;
	if (s->tgid != tgid || !s->node || msg.size < 0)
		return -EINVAL;
	if (copy_to_user(msg.buf, s->node->data, min(msg.size, s->node->size)))
		return -EFAULT;
	return 0;
}

/* returns the number of consumers that got the message */
static long data_push(struct mpsys_msg __user *umsg)
{
	struct mpsys_node *node;
	struct mpsys_msg msg;
	long n = 0;
	int i;

	if (copy_from_user(&msg, umsg, sizeof(msg)))
		return -EFAULT;
	if (msg.size < 0)
		return -EINVAL;

	ACQUIRE(mutex_intr, lock)(&data_lock);
	if (ACQUIRE_ERR(mutex_intr, &lock))
		return -ERESTARTSYS;

	for (i = 0; i < MPSYS_SLOTS; i++) {
		struct mpsys_slot *s = &slots[i];

		if (!s->tgid || s->key != msg.key || !s->waiting)
			continue;

		node = kzalloc(struct_size(node, data, msg.size),
			       GFP_KERNEL | __GFP_NOWARN);
		if (!node)
			return -ENOMEM;
		node->tgid = s->tgid;
		node->key = msg.key;
		node->size = msg.size;
		if (copy_from_user(node->data, msg.buf, msg.size)) {
			kfree(node);
			return -EFAULT;
		}
		list_add_tail(&node->list, &pushed_list);
		s->node = node;
		s->waiting = false;
		complete(&s->pushed);
		n++;
	}
	return n;
}

/* a consumer is done with a message */
static long data_return(struct mpsys_msg __user *umsg)
{
	pid_t tgid = task_tgid_nr(current);
	struct mpsys_node *node;
	struct mpsys_msg msg;

	if (copy_from_user(&msg, umsg, sizeof(msg)))
		return -EFAULT;

	guard(mutex)(&data_lock);

	/* from a main process that is gone: nothing to give back */
	if (msg.tgid != main_tgid)
		return 0;

	list_for_each_entry(node, &pushed_list, list)
		if (node->tgid == tgid && node->key == msg.key &&
		    node->size == msg.size) {
			node_return(node);
			return 0;
		}
	pr_err_ratelimited("mpsys: release node not found\n");
	return 0;
}

static long data_wait_return(struct mpsys_msg __user *umsg)
{
	struct mpsys_node *node;
	struct mpsys_msg msg;
	long ret = 0;

	if (copy_from_user(&msg, umsg, sizeof(msg)))
		return -EFAULT;
	if (msg.size < 0)
		return -EINVAL;

	do {
		if (wait_event_interruptible(returned_wait,
					     !list_empty_careful(&returned_list)))
			return -ERESTARTSYS;
		scoped_guard(mutex, &data_lock) {
			node = list_first_entry_or_null(&returned_list,
							struct mpsys_node, list);
			if (node)
				list_del(&node->list);
		}
	} while (!node);

	if (copy_to_user(msg.buf, node->data, min(msg.size, node->size)))
		ret = -EFAULT;
	kfree(node);
	return ret;
}

static long data_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	void __user *uarg = (void __user *)arg;

	pr_debug("mpsys: %d data ioctl %u\n", current->pid, _IOC_NR(cmd));

	switch (cmd) {
	case MPSYS_SET_MAIN:
		scoped_guard(mutex, &data_lock) {
			main_file = file;
			main_tgid = task_tgid_nr(current);
		}
		return 0;
	case MPSYS_REGISTER:
		return data_register(file);
	case MPSYS_GET_DATA:
		return data_get(file, uarg);
	case MPSYS_PUSH_DATA:
		return data_push(uarg);
	case MPSYS_RELEASE_DATA:
		return data_return(uarg);
	case MPSYS_WAIT_RELEASE:
		return data_wait_return(uarg);
	default:
		return -EINVAL;
	}
}

static int data_open(struct inode *inode, struct file *file)
{
	guard(mutex)(&data_lock);

	data_users++;
	return 0;
}

/*
 * Everything is tied to the file, not to the closing task: the last
 * reference may be dropped by a process that did not open it.
 */
static int data_release(struct inode *inode, struct file *file)
{
	struct mpsys_node *node, *tmp;
	int i;

	guard(mutex)(&data_lock);

	for (i = 0; i < MPSYS_SLOTS; i++) {
		struct mpsys_slot *s = &slots[i];

		if (!s->tgid || s->owner != file)
			continue;
		list_for_each_entry_safe(node, tmp, &pushed_list, list)
			if (node->tgid == s->tgid && node->key == s->key)
				node_return(node);
		s->tgid = 0;
		s->waiting = false;
		s->owner = NULL;
		s->node = NULL;
	}

	data_users--;
	if (main_file == file || !data_users) {
		main_file = NULL;
		main_tgid = 0;
		node_list_free(&pushed_list);
		node_list_free(&returned_list);
	}
	return 0;
}

static const struct file_operations data_fops = {
	.owner		= THIS_MODULE,
	.open		= data_open,
	.release	= data_release,
	.unlocked_ioctl	= data_ioctl,
};

static struct miscdevice data_misc = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "mpsys_data",
	.fops	= &data_fops,
};

#ifdef MPSYS_NNA

#define MPSYS_NMEM_ALLOC	_IOWR('c', 7, int)
#define MPSYS_NNA_LOCK		_IOWR('c', 8, int)
#define MPSYS_NNA_UNLOCK	_IOWR('c', 9, int)
#define MPSYS_NMEM_FREE		_IOWR('c', 10, int)

/* the NMEM_ALLOC argument */
struct mpsys_alloc {
	s32 size;
	u32 addr;	/* out: physical, 0 if the region is exhausted */
};

struct nmem_block {
	struct list_head list;
	struct file *owner;	/* NULL: free, may be handed out again */
	pid_t tgid;
	u32 addr;
	u32 size;
};

/* blocks in address order; [nmem_next, nmem_next + nmem_left) is unused */
static DEFINE_MUTEX(nmem_lock);
static LIST_HEAD(nmem_blocks);
static u32 nmem_next;
static u32 nmem_left;

/* not a mutex: the unlock may come from another task than the lock */
static DEFINE_SEMAPHORE(nna_sem, 1);
static DEFINE_MUTEX(nna_holder_lock);
static struct file *nna_holder;

/* give the free blocks at the top back to the unused part */
static void nmem_trim(void)
{
	struct nmem_block *b;

	while (!list_empty(&nmem_blocks)) {
		b = list_last_entry(&nmem_blocks, struct nmem_block, list);
		if (b->owner)
			break;
		nmem_next = b->addr;
		nmem_left += b->size;
		list_del(&b->list);
		kfree(b);
	}
}

static long nmem_alloc(struct file *file, struct mpsys_alloc __user *ureq)
{
	struct nmem_block *b;
	u32 addr = 0;
	u32 len;
	s32 size;

	if (get_user(size, &ureq->size))
		return -EFAULT;

	guard(mutex)(&nmem_lock);

	if (size <= 0)
		goto out;

	/* the libraries mmap() a block, so it has to start on a page */
	len = PAGE_ALIGN((u32)size);

	list_for_each_entry(b, &nmem_blocks, list)
		if (!b->owner && len <= b->size)
			goto take;

	if (len > nmem_left) {
		pr_err_ratelimited("mpsys: nmem is not enough (0x%x left, 0x%x asked)\n",
				   nmem_left, size);
		goto out;
	}
	b = kmalloc_obj(*b);
	if (!b)
		return -ENOMEM;
	b->addr = nmem_next;
	b->size = len;
	nmem_next += len;
	nmem_left -= len;
	list_add_tail(&b->list, &nmem_blocks);
take:
	b->owner = file;
	b->tgid = task_tgid_nr(current);
	addr = b->addr;
out:
	/* the address is also the return value */
	return put_user(addr, &ureq->addr) ? -EFAULT : addr;
}

/* frees one block of the calling process, the lowest */
static void nmem_free_one(void)
{
	pid_t tgid = task_tgid_nr(current);
	struct nmem_block *b;

	guard(mutex)(&nmem_lock);

	list_for_each_entry(b, &nmem_blocks, list)
		if (b->owner && b->tgid == tgid) {
			b->owner = NULL;
			break;
		}
	nmem_trim();
}

static void nmem_free_file(struct file *file)
{
	struct nmem_block *b;

	guard(mutex)(&nmem_lock);

	list_for_each_entry(b, &nmem_blocks, list)
		if (b->owner == file)
			b->owner = NULL;
	nmem_trim();
}

/* whether the accelerator may still be working for this file */
static bool nna_in_use(struct file *file)
{
	struct nmem_block *b;

	scoped_guard(mutex, &nna_holder_lock)
		if (nna_holder == file)
			return true;

	guard(mutex)(&nmem_lock);

	list_for_each_entry(b, &nmem_blocks, list)
		if (b->owner == file)
			return true;
	return false;
}

static void nna_unlock(struct file *only)
{
	guard(mutex)(&nna_holder_lock);

	if (nna_holder && (!only || nna_holder == only)) {
		nna_holder = NULL;
		up(&nna_sem);
	}
}

static long nna_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	pr_debug("mpsys: %d nna_lock ioctl %u\n", current->pid, _IOC_NR(cmd));

	switch (cmd) {
	case MPSYS_NMEM_ALLOC:
		return nmem_alloc(file, (void __user *)arg);
	case MPSYS_NNA_LOCK:
		if (down_interruptible(&nna_sem))
			return -EINTR;
		scoped_guard(mutex, &nna_holder_lock)
			nna_holder = file;
		return 0;
	case MPSYS_NNA_UNLOCK:
		nna_unlock(NULL);
		return 0;
	case MPSYS_NMEM_FREE:
		nmem_free_one();
		return 0;
	default:
		return -ENOTTY;
	}
}

static int nna_release(struct inode *inode, struct file *file)
{
	/*
	 * A process killed in the middle of a job leaves the accelerator
	 * running: let it finish before its memory and the lock move on.
	 */
	if (nna_in_use(file))
		msleep(500);
	nmem_free_file(file);
	nna_unlock(file);
	return 0;
}

static const struct file_operations nna_fops = {
	.owner		= THIS_MODULE,
	.release	= nna_release,
	.unlocked_ioctl	= nna_ioctl,
};

static struct miscdevice nna_misc = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "nna_lock",
	.fops	= &nna_fops,
};

static bool nna_registered;

/* a missing or unusable region only costs /dev/nna_lock */
static int __init nna_init(void)
{
	phys_addr_t base, size, rbase, rsize;
	int ret;

	if (ingenic_nmem_region(&base, &size) || !size) {
		pr_info("mpsys: no nmem= region, /dev/nna_lock not created\n");
		return 0;
	}
	/* the registers start at 256 MiB */
	if (base >= SZ_256M || size > SZ_256M - base) {
		pr_err("mpsys: nmem %pa+%pa is not in RAM\n", &base, &size);
		return 0;
	}
	if (!ingenic_rmem_region(&rbase, &rsize) &&
	    base < rbase + rsize && rbase < base + size) {
		pr_err("mpsys: nmem %pa+%pa overlaps rmem\n", &base, &size);
		return 0;
	}
	nmem_next = base;
	nmem_left = size;

	ret = misc_register(&nna_misc);
	nna_registered = !ret;
	return ret;
}

static void nna_exit(void)
{
	if (!nna_registered)
		return;
	misc_deregister(&nna_misc);
	/* no file is open, so every block is free and already trimmed */
	WARN_ON(!list_empty(&nmem_blocks));
}

#else

static int __init nna_init(void)
{
	return 0;
}

static void nna_exit(void)
{
}

#endif /* MPSYS_NNA */

static int __init mpsys_init(void)
{
	int i, ret;

	for (i = 0; i < MPSYS_SLOTS; i++)
		init_completion(&slots[i].pushed);

	ret = nna_init();
	if (ret)
		return ret;
	ret = misc_register(&data_misc);
	if (ret)
		nna_exit();
	return ret;
}
module_init(mpsys_init);

static void __exit mpsys_exit(void)
{
	misc_deregister(&data_misc);
	nna_exit();
}
module_exit(mpsys_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Ingenic multi-process system: frame sharing, nmem blocks, NNA lock");
