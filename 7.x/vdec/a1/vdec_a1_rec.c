// SPDX-License-Identifier: GPL-2.0
/*
 * A1 video decoder: a record of what libimp makes the decoder do, in debugfs
 *
 *   echo 1 > a1-vdec/record; cat a1-vdec/records > file &   ... ; echo 0 > a1-vdec/record
 *
 * Every command buffer as libimp hands it over, which holds all register
 * writes, the tables in memory that it points the decoder to, and the
 * registers read back when it is done. No pictures and no bitstream. A
 * record that finds no room is left out and leaves a gap in the sequence
 * numbers. tools/vdec-rec.py reads the file.
 */

#include <linux/debugfs.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/kfifo.h>
#include <linux/ktime.h>
#include <linux/log2.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/sizes.h>
#include <linux/soc/ingenic/rmem.h>
#include <linux/spinlock.h>
#include <linux/vmalloc.h>
#include <linux/wait.h>

#include "vdec_a1_rec.h"

#define REC_MAGIC	0x43455256	/* "VREC" */
#define REC_FIFO_SIZE	SZ_4M

enum rec_kind {
	REC_COMMANDS = 1,
	REC_TABLE = 2,			/* arg: the decoder register that points to it */
	REC_DONE = 3,			/* arg: how it ended */
};

struct rec_head {
	__u32 magic;
	__u16 kind;
	__u16 buf_id;
	__u32 seq;
	__u32 arg;
	__u64 time_ns;
	__u32 size;			/* of the data that follows, a multiple of 4 */
	__u32 reserved;
};

struct vdec_rec {
	struct device *dev;
	struct mutex mutex;		/* the reader, and switching on and off */
	wait_queue_head_t wait;
	spinlock_t lock;		/* the writers' side of the fifo, and below */
	struct kfifo fifo;
	bool on;
	u32 seq;
	u32 lost;
};

/* the decoder's pointers to tables that software fills, and what to keep */
static const struct {
	unsigned int reg;
	u32 size;
} rec_tables[] = {
	{ 167, SZ_2K },			/* H.265 tile sizes */
	{ 171, SZ_1K },			/* H.265 scaling lists */
	{ 175, SZ_4K },			/* H.264 CABAC, picture order, scaling lists */
};

#define CORE_BASE	0x1000

static void rec_write(struct vdec_rec *rec, enum rec_kind kind, unsigned int id, u32 arg,
		      const void *data, u32 size)
{
	struct rec_head head = {
		.magic = REC_MAGIC,
		.kind = kind,
		.buf_id = id,
		.arg = arg,
		.time_ns = ktime_get_ns(),
		.size = size,
	};
	unsigned long flags;

	spin_lock_irqsave(&rec->lock, flags);
	if (rec->on) {
		head.seq = rec->seq++;
		if (kfifo_avail(&rec->fifo) >= sizeof(head) + size) {
			kfifo_in(&rec->fifo, (void *)&head, sizeof(head));
			kfifo_in(&rec->fifo, data, size);
		} else {
			rec->lost++;
		}
	}
	spin_unlock_irqrestore(&rec->lock, flags);
	wake_up_interruptible(&rec->wait);
}

static void rec_table(struct vdec_rec *rec, unsigned int id, unsigned int reg, u32 phys, u32 size)
{
	phys_addr_t rmem, rmem_size;
	void *map;

	/* libimp's tables are in rmem: anything else is none */
	if (ingenic_rmem_region(&rmem, &rmem_size) || phys < rmem || size > rmem_size ||
	    phys - rmem > rmem_size - size)
		return;
	map = memremap(phys, size, MEMREMAP_WC);
	if (!map)
		return;
	rec_write(rec, REC_TABLE, id, reg, map, size);
	memunmap(map);
}

void vdec_rec_commands(struct vdec_rec *rec, unsigned int id, const u32 *words, u32 size)
{
	u32 i, k, n, first, count = size / 4;

	if (!rec || !READ_ONCE(rec->on))
		return;
	rec_write(rec, REC_COMMANDS, id, 0, words, size);

	for (i = 0; i < count; i += n) {
		u32 w = words[i];

		switch (w >> 27) {
		case 0x01:			/* write registers */
			n = 1 + ((w >> 16) & 0x7ff);
			first = ((w & 0xffff) - CORE_BASE) / 4;
			for (k = 0; k < ARRAY_SIZE(rec_tables); k++) {
				u32 at = rec_tables[k].reg - first;

				if ((w & 0xffff) >= CORE_BASE && at < n - 1 && i + 1 + at < count)
					rec_table(rec, id, rec_tables[k].reg,
						  words[i + 1 + at], rec_tables[k].size);
			}
			n = round_up(n, 2);
			break;
		case 0x16:			/* read registers */
		case 0x19:			/* jump */
			n = 4;
			break;
		default:
			n = 2;
		}
	}
}

void vdec_rec_done(struct vdec_rec *rec, unsigned int id, unsigned int result,
		   const void *status, u32 size)
{
	if (rec && READ_ONCE(rec->on))
		rec_write(rec, REC_DONE, id, result, status, size);
}

static ssize_t rec_read(struct file *filp, char __user *buf, size_t count, loff_t *pos)
{
	struct vdec_rec *rec = filp->private_data;
	unsigned int copied = 0;
	int ret;

	do {
		if (filp->f_flags & O_NONBLOCK) {
			if (kfifo_is_empty(&rec->fifo) && READ_ONCE(rec->on))
				return -EAGAIN;
		} else {
			ret = wait_event_interruptible(rec->wait,
						       !kfifo_is_empty(&rec->fifo) ||
						       !READ_ONCE(rec->on));
			if (ret)
				return ret;
		}
		ret = mutex_lock_interruptible(&rec->mutex);
		if (ret)
			return ret;
		if (kfifo_initialized(&rec->fifo))
			ret = kfifo_to_user(&rec->fifo, buf, count, &copied);
		mutex_unlock(&rec->mutex);
		if (ret)
			return ret;
		/* off and empty is the end of the file */
	} while (!copied && count && READ_ONCE(rec->on));
	return copied;
}

static const struct file_operations rec_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.read = rec_read,
};

static int rec_on_get(void *data, u64 *val)
{
	struct vdec_rec *rec = data;

	*val = READ_ONCE(rec->on);
	return 0;
}

static int rec_on_set(void *data, u64 val)
{
	struct vdec_rec *rec = data;
	int ret = 0;

	mutex_lock(&rec->mutex);
	if (val && !rec->on) {
		if (!kfifo_initialized(&rec->fifo)) {
			void *mem = vmalloc(REC_FIFO_SIZE);

			ret = mem ? kfifo_init(&rec->fifo, mem, REC_FIFO_SIZE) : -ENOMEM;
			if (ret) {
				vfree(mem);
				goto out;
			}
		}
		kfifo_reset(&rec->fifo);
		rec->seq = 0;
		rec->lost = 0;
		spin_lock_irq(&rec->lock);
		rec->on = true;
		spin_unlock_irq(&rec->lock);
	} else if (!val && rec->on) {
		spin_lock_irq(&rec->lock);
		rec->on = false;
		spin_unlock_irq(&rec->lock);
		dev_info(rec->dev, "%u records, %u lost\n", rec->seq, rec->lost);
	}
out:
	mutex_unlock(&rec->mutex);
	wake_up_interruptible(&rec->wait);
	return ret;
}
DEFINE_DEBUGFS_ATTRIBUTE(rec_on_fops, rec_on_get, rec_on_set, "%llu\n");

static void rec_exit(void *data)
{
	struct vdec_rec *rec = data;

	debugfs_lookup_and_remove("a1-vdec", NULL);
	if (kfifo_initialized(&rec->fifo))
		vfree(rec->fifo.kfifo.data);
}

/* a decoder without a record is as good: no error leaves here */
struct vdec_rec *vdec_rec_init(struct device *dev)
{
	struct vdec_rec *rec;
	struct dentry *dir;

	if (!IS_ENABLED(CONFIG_DEBUG_FS))
		return NULL;
	rec = devm_kzalloc(dev, sizeof(*rec), GFP_KERNEL);
	if (!rec)
		return NULL;
	rec->dev = dev;
	mutex_init(&rec->mutex);
	spin_lock_init(&rec->lock);
	init_waitqueue_head(&rec->wait);
	dir = debugfs_create_dir("a1-vdec", NULL);
	debugfs_create_file_unsafe("record", 0600, dir, rec, &rec_on_fops);
	debugfs_create_file("records", 0400, dir, rec, &rec_fops);
	if (devm_add_action_or_reset(dev, rec_exit, rec))
		return NULL;
	return rec;
}
