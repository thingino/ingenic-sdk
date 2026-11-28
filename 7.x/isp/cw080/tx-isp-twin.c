// SPDX-License-Identifier: GPL-2.0
/*
 * tx-isp-twin.c - 4.4-shaped twins of the kernel objects the CW080 firmware reads
 *
 * The firmware's file_operations handlers read struct file (private_data at
 * 136, f_flags at 32), the /proc show handlers read struct seq_file (private
 * at 76), and its IQ loader reads the struct file and inode it opened
 * (f_pos 56, f_inode 16, i_size 48). All of those are inlined loads at
 * 4.4.94 offsets. The firmware only ever receives these objects as
 * arguments of its own handlers, so each handler is registered through a
 * wrapper here that builds a 4.4-shaped twin on the stack, fills in the
 * fields the firmware reads (checked on every load through the argument in
 * the disassembly) and calls the firmware's code unmodified. Table entries
 * that take such an object (single_open_size, filp_open and friends) map the
 * twin back to the kernel's object through the pointer stored at offset 0.
 *
 * thread_info needs no twin: the firmware's inlined access_ok() (addr_limit
 * at 24($gp), which 7.x replaced with the syscall number) is satisfied by
 * fw_user_call() around the user-facing handlers.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/slab.h>
#include <linux/err.h>
#include <linux/poll.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/dma-mapping.h>
#include <linux/mutex.h>
#include <linux/thread_info.h>

#include <linux/uaccess.h>
#include <linux/xarray.h>
#include <linux/string.h>
#include <tx-isp-videodev.h>
#include "tx-isp-abi.h"
#include "tx-isp-twin.h"

/* slots of the 4.4 file_operations (27 members, 108 bytes) */
enum {
	F44_OWNER, F44_LLSEEK, F44_READ, F44_WRITE, F44_READ_ITER,
	F44_WRITE_ITER, F44_ITERATE, F44_POLL, F44_UNLOCKED_IOCTL,
	F44_COMPAT_IOCTL, F44_MMAP, F44_OPEN, F44_FLUSH, F44_RELEASE,
	F44_FSYNC, F44_AIO_FSYNC, F44_FASYNC, F44_LOCK, F44_SENDPAGE,
	F44_GET_UNMAPPED_AREA, F44_CHECK_FLAGS, F44_FLOCK,
	F44_SPLICE_WRITE, F44_SPLICE_READ, F44_SETLEASE, F44_FALLOCATE,
	F44_SHOW_FDINFO, F44_COUNT
};

#define F44(f, i)	(((void * const *)(f))[i])

/* ---- the twins ------------------------------------------------------------ */

struct fw_file {
	u8 b[FILE44_SIZE] __aligned(8);
};

struct fw_seq {
	u8 b[SEQ44_SIZE] __aligned(8);
};

static void *file_twin(struct fw_file *t, struct file *file, void *private)
{
	memset(t, 0, sizeof(*t));
	FW(t->b, FILE44_REAL, struct file *) = file;
	FW(t->b, FILE44_F_FLAGS, unsigned int) = file->f_flags;
	FW(t->b, FILE44_F_MODE, unsigned int) = file->f_mode;
	FW(t->b, FILE44_PRIVATE_DATA, void *) = private;
	return t->b;
}

static struct file *file_real(void *twin)
{
	return FW(twin, FILE44_REAL, struct file *);
}

/*
 * The firmware's inlined access_ok() loads addr_limit from 24($gp), where
 * 4.4.94's thread_info kept it; 7.x keeps the syscall number there. Around
 * every user-facing handler call that word holds 4.4's USER_DS, so the
 * firmware's checks mean what they did, and it is put back afterwards.
 */
#define FW_USER_DS	0x80000000UL

#define fw_user_call(expr)						\
({									\
	long __sv = current_thread_info()->syscall;			\
	typeof(expr) __r;						\
									\
	current_thread_info()->syscall = FW_USER_DS;			\
	__r = (expr);							\
	current_thread_info()->syscall = __sv;				\
	__r;								\
})

/* ---- misc and cdev fops ---------------------------------------------------- */

static struct fw_fops *fw_of(struct file *file)
{
	return container_of(file->f_op, struct fw_fops, fops);
}

static int fw_open(struct inode *inode, struct file *file)
{
	struct fw_fops *t = fw_of(file);
	int (*open)(void *, void *) = t->orig[F44_OPEN];
	struct fw_file tw;
	void *priv, *tp;
	int ret;

	/* misc_open() left the registered twin there; 4.4 left the firmware's own */
	if (t->blob)
		file->private_data = t->blob;
	if (!open)
		return 0;
	priv = file->private_data;
	tp = file_twin(&tw, file, priv);
	ret = open(inode, tp);
	if (!ret && FW(tp, FILE44_PRIVATE_DATA, void *) != priv)
		file->private_data = FW(tp, FILE44_PRIVATE_DATA, void *);
	return ret;
}

/* the width and height of each frame channel, by open file (see cw080_fill_joint) */
static DEFINE_XARRAY(cw080_chan_fmt);

static int fw_release(struct inode *inode, struct file *file)
{
	struct fw_fops *t = fw_of(file);
	int (*release)(void *, void *) = t->orig[F44_RELEASE];
	struct fw_file tw;

	xa_erase(&cw080_chan_fmt, (unsigned long)file);
	if (!release)
		return 0;
	return release(inode, file_twin(&tw, file, file->private_data));
}

/*
 * The SDK's PRJ010 firmware (isp_20260130a) is a PRJ008 build and answers the
 * driver-version ioctl with "PRJ008" and interface 20251107a; the CW080's
 * libimp (2.0.0 and 2.1.0) takes the T32 Pro's answer, "PRJ009" and 20260317a
 * ("PRJ010" with it is refused), and the SDK ships no newer firmware.
 */
struct cw080_isp_version {
	char cpu[32];
	char version[64];
};

static void cw080_fix_version(void __user *uarg)
{
	struct cw080_isp_version v;

	if (copy_from_user(&v, uarg, sizeof(v)))
		return;
	strscpy(v.cpu, "PRJ009", sizeof(v.cpu));
	strscpy(v.version, "20260317a", sizeof(v.version));
	if (copy_to_user(uarg, &v, sizeof(v)))
		pr_warn("cw080-isp: version rewrite failed\n");
}

/*
 * libimp's IQ bin check on a CW080 wants the firmware's answer to the default
 * bin ioctl (880 bytes in, 880 out) to carry the bin format version as an
 * integer at offset 863 and a SoC name of PRJ009 or PRJ010 at 871; the
 * PRJ008-built firmware's lib_tisp_get_bin_info() fills those two 8-byte
 * fields with "1.00" and "PRJ008". Only the tx-isp node implements this
 * command.
 */
#define CW080_BIN_INFO_VER	863
#define CW080_BIN_INFO_SOC	871

static unsigned int bin_format = 1;
module_param(bin_format, uint, 0444);
MODULE_PARM_DESC(bin_format, "bin format version the default bin ioctl reports, as libimp reads it from the bin header");

static void cw080_fix_bin_info(void __user *uarg)
{
	u32 ver = bin_format;
	char soc[8] = "PRJ010";

	/* the 4 integer bytes overwrite the start of the 8-byte field, whose tail is NUL */
	if (copy_to_user((char __user *)uarg + CW080_BIN_INFO_VER, &ver, sizeof(ver)) ||
	    copy_to_user((char __user *)uarg + CW080_BIN_INFO_SOC, soc, sizeof(soc)))
		pr_warn("cw080-isp: bin info rewrite failed\n");
}

/*
 * The 2.1.0 libimp does not fill in the joint part of a queued buffer (the
 * chroma address, stride, size and a state of 1), which the T33-built firmware
 * insists on for every user-pointer buffer. The user pointer is the buffer's
 * physical address, and so is the chroma address. The frame size comes from
 * the format the channel was given; this assumes NV12 without crop or
 * scaler, the chroma plane directly after the luma plane and a stride of the
 * width. The joint part is written into the caller's own QBUF argument,
 * which libimp rebuilds for every queued buffer. There is no channel or
 * buffer count here: the size is kept per open file, the rest per call.
 */
#define CW080_FMT_WIDTH		4
#define CW080_FMT_HEIGHT	8
#define CW080_BUF_JOINT		64

struct cw080_joint {
	u32 uv_addr;
	u32 stride;
	u32 state;
	u16 width;
	u16 height;
};

static void cw080_note_format(struct file *file, void __user *uarg)
{
	u32 wh[3];

	/* struct frame_image_format: type, then pix.width and pix.height */
	if (copy_from_user(wh, uarg, sizeof(wh)))
		return;
	/* xa_mk_value() holds 31 bits on mips32 */
	if (!wh[1] || !wh[2] || wh[1] > 0x7fff || wh[2] > 0xffff)
		return;
	xa_store(&cw080_chan_fmt, (unsigned long)file,
		 xa_mk_value((wh[1] << 16) | (wh[2] & 0xffff)), GFP_KERNEL);
}

static void cw080_fill_joint(struct file *file, void __user *uarg)
{
	void *e = xa_load(&cw080_chan_fmt, (unsigned long)file);
	struct cw080_joint j;
	u32 memory, userptr, w, h;

	if (!xa_is_value(e) ||
	    copy_from_user(&j, (char __user *)uarg + CW080_BUF_JOINT, sizeof(j)) ||
	    get_user(memory, (u32 __user *)((char __user *)uarg + 48)) ||
	    get_user(userptr, (u32 __user *)((char __user *)uarg + 52)))
		return;
	if (j.state == 1 || memory != 2)
		return;
	w = xa_to_value(e) >> 16;
	h = xa_to_value(e) & 0xffff;
	j.uv_addr = userptr + w * h;
	j.stride = w;
	j.state = 1;
	j.width = w;
	j.height = h;
	if (copy_to_user((char __user *)uarg + CW080_BUF_JOINT, &j, sizeof(j)))
		pr_warn("cw080-isp: queued buffer rewrite failed\n");
}

static long fw_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	long (*ioctl)(void *, unsigned int, unsigned long) =
		fw_of(file)->orig[F44_UNLOCKED_IOCTL];
	struct fw_file tw;
	long ret;

	if (cmd == TISP_VIDIOC_QBUF)
		cw080_fill_joint(file, (void __user *)arg);
	ret = fw_user_call(ioctl(file_twin(&tw, file, file->private_data), cmd, arg));
	if (ret >= 0 && cmd == TISP_VIDIOC_SET_FRAME_FORMAT)
		cw080_note_format(file, (void __user *)arg);

	if (ret >= 0 && cmd == TISP_VIDIOC_DRIVER_VERSION)
		cw080_fix_version((void __user *)arg);
	else if (ret >= 0 && cmd == TISP_VIDIOC_DEFAULT_BIN)
		cw080_fix_bin_info((void __user *)arg);
	return ret;
}

static ssize_t fw_read(struct file *file, char __user *buf, size_t count, loff_t *ppos)
{
	ssize_t (*read)(void *, char __user *, size_t, loff_t *) =
		fw_of(file)->orig[F44_READ];
	struct fw_file tw;

	return fw_user_call(read(file_twin(&tw, file, file->private_data), buf, count, ppos));
}

static ssize_t fw_write(struct file *file, const char __user *buf, size_t count,
			loff_t *ppos)
{
	ssize_t (*write)(void *, const char __user *, size_t, loff_t *) =
		fw_of(file)->orig[F44_WRITE];
	struct fw_file tw;

	return fw_user_call(write(file_twin(&tw, file, file->private_data), buf, count, ppos));
}

/* poll_wait() hands the file to the kernel, so the poll handler gets the real one */
static __poll_t fw_poll(struct file *file, struct poll_table_struct *wait)
{
	__poll_t (*poll)(void *, void *) = fw_of(file)->orig[F44_POLL];

	return poll(file, wait);
}

void fw_fops_init(struct fw_fops *t, const void *f44, void *blob)
{
	int i;

	memset(t, 0, sizeof(*t));
	t->blob = blob;
	for (i = 0; i < F44_COUNT; i++)
		t->orig[i] = F44(f44, i);
	t->fops.owner = (struct module *)t->orig[F44_OWNER];
	t->fops.open = fw_open;
	t->fops.release = fw_release;
	if (t->orig[F44_UNLOCKED_IOCTL])
		t->fops.unlocked_ioctl = fw_ioctl;
	if (t->orig[F44_READ])
		t->fops.read = fw_read;
	if (t->orig[F44_WRITE])
		t->fops.write = fw_write;
	if (t->orig[F44_POLL])
		t->fops.poll = fw_poll;
	for (i = 0; i < F44_COUNT; i++) {
		if (!t->orig[i])
			continue;
		switch (i) {
		case F44_OWNER: case F44_OPEN: case F44_RELEASE:
		case F44_UNLOCKED_IOCTL: case F44_READ: case F44_WRITE:
		case F44_POLL:
			break;
		default:
			pr_warn("cw080-isp: fops member %d not carried over\n", i);
		}
	}
}

/* ---- /proc ------------------------------------------------------------------ */

struct fw_seq_ctx {
	int (*show)(void *seq, void *v);
	void *data;
};

struct fw_proc {
	struct proc_ops ops;
	const void *orig[F44_COUNT];
	void *data;
	struct proc_dir_entry *de;
};

static struct fw_proc *fw_proc_of(struct file *file)
{
	return pde_data(file_inode(file));
}

static void *seq_twin(struct fw_seq *t, struct seq_file *seq)
{
	struct fw_seq_ctx *ctx = seq->private;

	memset(t, 0, sizeof(*t));
	FW(t->b, SEQ44_REAL, struct seq_file *) = seq;
	FW(t->b, SEQ44_PRIVATE, void *) = ctx->data;
	return t->b;
}

struct seq_file *cw080_seq_real(void *twin)
{
	return FW(twin, SEQ44_REAL, struct seq_file *);
}

static int fw_single_show(struct seq_file *seq, void *v)
{
	struct fw_seq_ctx *ctx = seq->private;
	struct fw_seq st;

	return ctx->show(seq_twin(&st, seq), v);
}

int cw080_single_open_size(struct file *twin, int (*show)(struct seq_file *, void *),
			 void *data, size_t size)
{
	struct fw_seq_ctx *ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	int ret;

	if (!ctx)
		return -ENOMEM;
	ctx->show = (void *)show;
	ctx->data = data;
	ret = single_open_size(file_real(twin), fw_single_show, ctx, size);
	if (ret)
		kfree(ctx);
	return ret;
}

static int fw_single_release_real(struct inode *inode, struct file *file)
{
	struct seq_file *seq = file->private_data;
	struct fw_seq_ctx *ctx = seq ? seq->private : NULL;
	int ret = single_release(inode, file);

	kfree(ctx);
	return ret;
}

int cw080_single_release(struct inode *inode, struct file *twin)
{
	return fw_single_release_real(inode, file_real(twin));
}

ssize_t cw080_seq_read(struct file *twin, char __user *buf, size_t size, loff_t *ppos)
{
	return seq_read(file_real(twin), buf, size, ppos);
}

loff_t cw080_seq_lseek(struct file *twin, loff_t offset, int whence)
{
	return seq_lseek(file_real(twin), offset, whence);
}

/* the file twin of a single_open() proc file carries the seq twin as private_data */
static void *proc_file_twin(struct fw_file *tf, struct fw_seq *ts, struct file *file)
{
	struct seq_file *seq = file->private_data;

	return file_twin(tf, file, seq ? seq_twin(ts, seq) : NULL);
}

static int fw_proc_open(struct inode *inode, struct file *file)
{
	struct fw_proc *p = pde_data(inode);
	int (*open)(void *, void *) = p->orig[F44_OPEN];
	struct fw_file tf;

	return open(inode, file_twin(&tf, file, NULL));
}

static ssize_t fw_proc_write(struct file *file, const char __user *buf, size_t count,
			     loff_t *ppos)
{
	ssize_t (*write)(void *, const char __user *, size_t, loff_t *) =
		fw_proc_of(file)->orig[F44_WRITE];
	struct fw_file tf;
	struct fw_seq ts;

	return fw_user_call(write(proc_file_twin(&tf, &ts, file), buf, count, ppos));
}

static long fw_proc_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	long (*ioctl)(void *, unsigned int, unsigned long) =
		fw_proc_of(file)->orig[F44_UNLOCKED_IOCTL];
	struct fw_file tf;
	struct fw_seq ts;

	return fw_user_call(ioctl(proc_file_twin(&tf, &ts, file), cmd, arg));
}

static int fw_proc_release(struct inode *inode, struct file *file)
{
	int (*release)(void *, void *) = fw_proc_of(file)->orig[F44_RELEASE];
	struct fw_file tf;
	struct fw_seq ts;

	return release(inode, proc_file_twin(&tf, &ts, file));
}

static struct fw_proc *fw_procs[64];
static DEFINE_MUTEX(fw_proc_lock);

/* the firmware's table-driven seq helpers, recognized by address */
extern char private_seq_read[], private_seq_lseek[], private_single_release[];

struct proc_dir_entry *cw080_proc_create_data(const char *name, umode_t mode,
					    struct proc_dir_entry *parent,
					    const void *f44, void *data)
{
	struct fw_proc *p = kzalloc(sizeof(*p), GFP_KERNEL);
	int i;

	if (!p)
		return NULL;
	for (i = 0; i < F44_COUNT; i++)
		p->orig[i] = F44(f44, i);
	p->data = data;
	if (p->orig[F44_OPEN])
		p->ops.proc_open = fw_proc_open;
	if (p->orig[F44_READ] == private_seq_read)
		p->ops.proc_read = seq_read;
	if (p->orig[F44_LLSEEK] == private_seq_lseek)
		p->ops.proc_lseek = seq_lseek;
	if (p->orig[F44_RELEASE] == private_single_release)
		p->ops.proc_release = fw_single_release_real;
	else if (p->orig[F44_RELEASE])
		p->ops.proc_release = fw_proc_release;
	if (p->orig[F44_WRITE])
		p->ops.proc_write = fw_proc_write;
	if (p->orig[F44_UNLOCKED_IOCTL])
		p->ops.proc_ioctl = fw_proc_ioctl;
	if (p->orig[F44_MMAP])
		pr_debug("cw080-isp: proc %s: mmap not carried over\n", name);
	p->de = proc_create_data(name, mode, parent, &p->ops, p);
	if (!p->de)
		goto err;
	mutex_lock(&fw_proc_lock);
	for (i = 0; i < ARRAY_SIZE(fw_procs); i++) {
		if (!fw_procs[i]) {
			fw_procs[i] = p;
			break;
		}
	}
	mutex_unlock(&fw_proc_lock);
	if (i == ARRAY_SIZE(fw_procs)) {
		proc_remove(p->de);
		goto err;
	}
	return p->de;
err:
	kfree(p);
	return NULL;
}

void *cw080_proc_data(const struct inode *inode)
{
	struct fw_proc *p = pde_data(inode);

	return p->data;
}

/* proc_remove() on a directory takes its entries with it: free their ops after */
void cw080_proc_remove(struct proc_dir_entry *de)
{
	int i;

	proc_remove(de);
	mutex_lock(&fw_proc_lock);
	for (i = 0; i < ARRAY_SIZE(fw_procs); i++) {
		if (fw_procs[i] && fw_procs[i]->de == de) {
			kfree(fw_procs[i]);
			fw_procs[i] = NULL;
		}
	}
	mutex_unlock(&fw_proc_lock);
}

/* ---- vfs: the IQ file -------------------------------------------------------- */

struct fw_vfile {
	struct fw_file f;
	u8 inode[64] __aligned(8);
	struct file *real;
};


struct file *cw080_filp_open(const char *path, int flags, umode_t mode)
{
	struct file *real = filp_open(path, flags, mode);
	struct fw_vfile *h;

	if (IS_ERR(real))
		return real;
	h = kzalloc(sizeof(*h), GFP_KERNEL);
	if (!h) {
		filp_close(real, NULL);
		return ERR_PTR(-ENOMEM);
	}
	h->real = real;
	FW(h->f.b, FILE44_REAL, struct file *) = real;
	FW(h->f.b, FILE44_F_FLAGS, unsigned int) = real->f_flags;
	FW(h->f.b, FILE44_F_INODE, void *) = h->inode;
	FW(h->inode, INODE44_I_SIZE, loff_t) = i_size_read(file_inode(real));
	return (struct file *)h->f.b;
}

int cw080_filp_close(struct file *handle, void *id)
{
	struct fw_vfile *h = container_of((void *)handle, struct fw_vfile, f);
	int ret;

	if (IS_ERR_OR_NULL(handle))
		return -EBADF;
	ret = filp_close(h->real, id);
	kfree(h);
	return ret;
}

ssize_t cw080_vfs_read(struct file *handle, char __user *buf, size_t count, loff_t *pos)
{
	struct fw_vfile *h = container_of((void *)handle, struct fw_vfile, f);

	return kernel_read(h->real, (void __force *)buf, count, pos);
}

ssize_t cw080_vfs_write(struct file *handle, const char __user *buf, size_t count,
		      loff_t *pos)
{
	struct fw_vfile *h = container_of((void *)handle, struct fw_vfile, f);

	return kernel_write(h->real, (const void __force *)buf, count, pos);
}

loff_t cw080_vfs_llseek(struct file *handle, loff_t offset, int whence)
{
	struct fw_vfile *h = container_of((void *)handle, struct fw_vfile, f);
	loff_t pos = vfs_llseek(h->real, offset, whence);

	if (pos >= 0)
		FW(h->f.b, FILE44_F_POS, loff_t) = pos;
	return pos;
}

/* ---- IVDC: dma_alloc_coherent() inlined against 4.4's mips_dma_map_ops ------- */

static void *cw080_ivdc_alloc(struct device *dev, size_t size, dma_addr_t *handle,
			    gfp_t gfp, unsigned long attrs)
{
	struct device *d = cw080_any_dev();

	return d ? dma_alloc_coherent(d, size, handle, GFP_KERNEL) : NULL;
}

static void cw080_ivdc_free(struct device *dev, size_t size, void *vaddr,
			  dma_addr_t handle, unsigned long attrs)
{
	struct device *d = cw080_any_dev();

	if (d)
		dma_free_coherent(d, size, vaddr, handle);
}

static void cw080_ivdc_sync(struct device *dev, dma_addr_t addr, size_t size,
			    enum dma_data_direction dir)
{
	struct device *d = cw080_any_dev();

	if (d && pfn_valid(PHYS_PFN(addr)))
		dma_sync_single_for_device(d, addr, size, dir);
}

/*
 * Members of 4.4 struct dma_map_ops. The firmware reads only
 * sync_single_for_device (slot 9, offset 36) through mips_dma_map_ops: NULL
 * device, physical address, DMA_FROM_DEVICE, on a queued buffer. Buffers
 * outside the kernel's memory (rmem) need no sync, pfn_valid() skips them.
 * alloc (0) and free (1) serve its inlined dma_alloc_coherent().
 */
static void *cw080_dma_ops[10] = {
	[0] = cw080_ivdc_alloc,
	[1] = cw080_ivdc_free,
	[9] = cw080_ivdc_sync,
};

/* the firmware's mips_dma_map_ops, a pointer to the table */
void *cw080_dma_map_ops = cw080_dma_ops;

int cw080_dma_alloc_from_coherent_44(struct device *dev, ssize_t size,
				   dma_addr_t *handle, void **ret)
{
	return 0;
}

int cw080_dma_release_from_coherent_44(struct device *dev, int order, void *vaddr)
{
	return 0;
}

/* ---- clocks and warnings the firmware calls directly ------------------------- */

void cw080_warn_slowpath_null_44(const char *file, int line)
{
	pr_warn("cw080-isp: firmware warning at %s:%d\n", file, line);
}
