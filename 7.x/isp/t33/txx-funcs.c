// SPDX-License-Identifier: GPL-2.0
/*
 * txx-funcs.c - translators for the T33 ISP firmware's 4.4 kernel calls
 *
 * Two kinds of entry point live here: the private_* entry points of tx-isp-abi.c
 * that need more than a one-line wrapper (vfs, kmalloc, dma), and
 * the t33_*_44 functions the Kbuild redirects the firmware's direct imports
 * to with objcopy.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/irqflags.h>
#include <linux/pfn.h>
#include <linux/mm.h>
#include <linux/vmalloc.h>
#include <linux/sizes.h>
#include <linux/dma-mapping.h>
#include <linux/timekeeping.h>
#include <linux/device.h>
#include <linux/sched.h>
#include <net/net_namespace.h>
#include <linux/clk.h>
#include <linux/workqueue.h>

#include <rmem_cache.h>
#include <txx-funcs.h>
#include <tx-isp-device.h>
#include "tx-isp-abi.h"
#include "../fw-mem.h"

/*
 * The firmware is the vendor's 5.x build: its masks use 7.x's bit layout
 * (GFP_KERNEL is 0xcc0) except for 0x200, the __GFP_ATOMIC bit of GFP_ATOMIC
 * (0xa20) that later kernels dropped. Translating them as 4.4 masks kept
 * only __GFP_IO | __GFP_FS: no reclaim, no compaction.
 */
#define GFP_5X_ATOMIC	0x200u

static gfp_t t33_gfp(gfp_t gfp)
{
	return gfp & __GFP_BITS_MASK & ~GFP_5X_ATOMIC;
}

unsigned long t33_jiffies_from_44(unsigned long j)
{
	return DIV_ROUND_UP(j * HZ, 100);
}

void *t33_priv_kmalloc(size_t s, gfp_t gfp)
{
	return fw_kmalloc(s, t33_gfp(gfp));
}

void *t33_priv_vmalloc(size_t s)
{
	return fw_vmalloc(s);
}

void t33_priv_kfree(void *p)
{
	fw_kfree(p);
}

/*
 * The buffers above 32 KB that every stream start asks for. The page
 * allocator may not find them again once memory is short or fragmented.
 */
static const size_t t33_reserve[] = {
	SZ_256K, SZ_256K,		/* 153600 twice */
	SZ_128K, SZ_128K, SZ_128K,	/* 118784, 86156, 78880 */
	SZ_64K,				/* 34496 */
};

int t33_pool_reserve(void)
{
	return fw_pool_reserve(t33_reserve, ARRAY_SIZE(t33_reserve));
}

void t33_pool_drain(void)
{
	fw_pool_drain();
}

/*
 * The firmware inlines kmalloc() of constant sizes as
 * kmem_cache_alloc(kmalloc_caches[idx], gfp) with 3.10's array of
 * 1 << idx byte caches. 7.x has a 2-D array of caches that it does not
 * export in a usable shape, so the array is ours and its "caches" are the
 * sizes; t33_kmem_cache_alloc_44() turns them back into kmalloc().
 */
void *t33_kmalloc_caches[14] = {
	[3] = (void *)8, [4] = (void *)16, [5] = (void *)32, [6] = (void *)64,
	[7] = (void *)128, [8] = (void *)256, [9] = (void *)512,
	[10] = (void *)1024, [11] = (void *)2048, [12] = (void *)4096,
	[13] = (void *)8192,
};

void *t33_kmem_cache_alloc_44(void *cache, gfp_t gfp)
{
	return fw_kmalloc((unsigned long)cache, t33_gfp(gfp));
}

/* targets of the objcopy --redefine-sym rewrites in the Kbuild */

static struct class *t33_classes[4];
static DEFINE_MUTEX(t33_class_lock);

/* 7.x dropped the owner and key arguments */
struct class *t33_class_create_44(struct module *owner, const char *name,
				   struct lock_class_key *key)
{
	struct class *c = class_create(name);
	int i;

	if (IS_ERR(c))
		return c;
	mutex_lock(&t33_class_lock);
	for (i = 0; i < ARRAY_SIZE(t33_classes); i++) {
		if (!t33_classes[i]) {
			t33_classes[i] = c;
			break;
		}
	}
	mutex_unlock(&t33_class_lock);
	return c;
}

static bool t33_class_take(struct class *c, bool drop)
{
	bool live = false;
	int i;

	mutex_lock(&t33_class_lock);
	for (i = 0; i < ARRAY_SIZE(t33_classes); i++) {
		if (c && t33_classes[i] == c) {
			live = true;
			if (drop)
				t33_classes[i] = NULL;
		}
	}
	mutex_unlock(&t33_class_lock);
	return live;
}

/* the firmware's tuning-node teardown runs twice (see t33_cdev_del_44) */
void t33_class_destroy_44(struct class *c)
{
	if (t33_class_take(c, true))
		class_destroy(c);
}

void t33_device_destroy_44(struct class *c, dev_t devt)
{
	if (t33_class_take(c, false))
		device_destroy(c, devt);
}

/* dev is the address of the firmware's own struct device */
void *t33_dev_get_drvdata_44(const struct device *dev)
{
	return t33_dev_get_drvdata(dev);
}

/* 4.4's PDE_DATA(inode): the firmware's data behind tx-isp-twin.c's proc entry */
void *t33_pde_data_44(const struct inode *inode)
{
	return t33_proc_data(inode);
}

/* the firmware inlines might_fault()/might_sleep() into its user copies */
void t33_might_sleep_44(const char *file, int line, int preempt_offset)
{
}

/* the firmware inlines preempt_enable(); this kernel is not preemptible */
void t33_preempt_schedule_44(void)
{
	schedule();
}

signed long t33_schedule_timeout_44(signed long timeout)
{
	if (timeout > 0 && timeout != MAX_SCHEDULE_TIMEOUT)
		timeout = t33_jiffies_from_44(timeout);
	return schedule_timeout(timeout);
}

/*
 * 3.10's seq_printf() returned 0 on success and -1 on overflow, and the
 * firmware's show() callbacks add those results up as their status. 7.x
 * returns void.
 */
int t33_seq_printf_44(void *twin, const char *fmt, ...)
{
	struct seq_file *m = t33_seq_real(twin);
	va_list args;

	va_start(args, fmt);
	seq_vprintf(m, fmt, args);
	va_end(args);
	return seq_has_overflowed(m) ? -1 : 0;
}

/* ---- net ---- */
struct net *t33_priv_get_init_net(void)
{
	return &init_net;
}

/*
 * ---- dma -------------------------------------------------------------------
 *
 * dma_cache_sync() is gone. What the firmware syncs is its own buffers in the
 * kernel's RAM and, when one is queued, a frame buffer in rmem, which libimp
 * maps cached.
 */
static void t33_sync(struct device *dev, phys_addr_t paddr, size_t size,
		     enum dma_data_direction dir)
{
	rmem_cache_sync_for_device(t33_any_dev(), paddr, size, dir);
}

void t33_priv_dma_cache_sync(struct device *dev, void *vaddr, size_t size,
			     enum dma_data_direction dir)
{
	unsigned long va = (unsigned long)vaddr;
	size_t off, chunk;

	/*
	 * A vmalloc address has no fixed physical alias: masking it gives an
	 * unrelated page. Sync such buffers page by page.
	 */
	if (is_vmalloc_addr(vaddr)) {
		for (off = 0; off < size; off += chunk) {
			struct page *pg = vmalloc_to_page(vaddr + off);

			chunk = min_t(size_t, size - off,
				      PAGE_SIZE - offset_in_page(va + off));
			if (pg)
				t33_sync(dev, page_to_phys(pg) +
					 offset_in_page(va + off), chunk, dir);
		}
		return;
	}
	if (va >= CKSEG0 && va < CKSEG2)
		t33_sync(dev, CPHYSADDR(va), size, dir);
}

/* weak hook the firmware calls with a physical address */
void private_dma_sync_single_for_device(struct device *dev, dma_addr_t addr,
					size_t size, enum dma_data_direction dir)
{
	t33_sync(dev, addr, size, dir);
}

/*
 * ---- clocks ------------------------------------------------------------------
 *
 * ispcore_set_clk_parent() asks for "mpll"/"sclka" and re-parents the ISP
 * clock. Parents are chosen by the CGU driver when it sets the rate, and the
 * names are not registered as clkdev aliases, so a missing parent is not an
 * error and the re-parenting is a no-op.
 */
struct clk *t33_clk_get_44(struct device *dev, const char *id)
{
	/* a firmware-owned dev would be read past the end of its object */
	return clk_get(NULL, id);
}

int t33_clk_set_parent_44(struct clk *clk, struct clk *parent)
{
	if (IS_ERR_OR_NULL(parent))
		return 0;
	return clk_set_parent(clk, parent);
}

/*
 * ---- direct imports with a changed shape ----------------------------------
 */

/*
 * The firmware's only ioremap_prot() call (the AE parameter block) passes
 * 0x400, 5.15's _CACHE_UNCACHED (2 << 9); its _CACHE_CACHABLE_NONCOHERENT
 * is 3 << 9. The page bits differ on 7.x, so map by cache mode.
 */
#define PROT515_CACHE_MASK	0xe00
#define PROT515_CACHABLE	0x600

void __iomem *t33_ioremap_prot_44(phys_addr_t phys, unsigned long size, unsigned long flags)
{
	if ((flags & PROT515_CACHE_MASK) == PROT515_CACHABLE)
		return ioremap_cache(phys, size);
	return ioremap(phys, size);
}

int t33_single_open_44(struct file *twin, int (*show)(struct seq_file *, void *), void *data)
{
	return t33_single_open_size(twin, show, data, 0);
}

/*
 * The firmware's static work_structs (fs_work0.., fd_work0..) and its inline
 * INIT_WORK() hold the data word of the kernel it was built against: 5.15's
 * WORK_STRUCT_NO_POOL, 0xffffffe0 (4.4's is 0xfffffe00). On 7.x the same word
 * reads as a disable depth of 0xffff, so queue_work() refuses the item for
 * good and the AE results never reach the sensor. The first queueing of a work
 * resets the word, later ones find the pending bit or a live 7.x state.
 */
#define WORK44_NO_POOL		0xfffffe00u
#define WORK515_NO_POOL		0xffffffe0u

static void t33_work_reset(struct work_struct *work)
{
	unsigned long data = atomic_long_read(&work->data);

	if (data == WORK44_NO_POOL || data == WORK515_NO_POOL)
		atomic_long_set(&work->data, (unsigned long)WORK_STRUCT_NO_POOL);
}

bool t33_queue_work_44(struct work_struct *work)
{
	t33_work_reset(work);
	return queue_work(system_wq, work);
}

bool t33_queue_work_on_44(int cpu, struct workqueue_struct *wq, struct work_struct *work)
{
	t33_work_reset(work);
	return queue_work_on(cpu, wq, work);
}

/*
 * The frame works follow the attribute pointer of the active sensor, which the
 * firmware clears when the input is deselected. The interrupts are off by then,
 * but the works they queued last may still be pending or running. Do not flush:
 * a waiting flip would start the stopped sensor again.
 */
extern struct work_struct fs_work0, fs_work1, fs_work2, fs_work3;
extern struct work_struct fd_work0, fd_work1, fd_work2, fd_work3;
extern struct tx_isp_subdev_sensor_ops t33_ispcore_sensor_ops;

static struct work_struct * const t33_frame_works[] = {
	&fs_work0, &fs_work1, &fs_work2, &fs_work3,
	&fd_work0, &fd_work1, &fd_work2, &fd_work3,
};

static int (*t33_fw_sync_sensor_attr)(struct tx_isp_subdev *sd, void *arg);

static int t33_sync_sensor_attr(struct tx_isp_subdev *sd, void *arg)
{
	int i;

	if (!arg) {
		for (i = 0; i < ARRAY_SIZE(t33_frame_works); i++) {
			t33_work_reset(t33_frame_works[i]);
			cancel_work_sync(t33_frame_works[i]);
		}
	}
	return t33_fw_sync_sensor_attr(sd, arg);
}

void t33_frame_works_init(void)
{
	t33_fw_sync_sensor_attr = t33_ispcore_sensor_ops.sync_sensor_attr;
	t33_ispcore_sensor_ops.sync_sensor_attr = t33_sync_sensor_attr;
}

/* the vendor kernel's rmem carve-out, which the firmware range-checks buffers against */
unsigned long t33_rmem_base;
unsigned long t33_rmem_size;


char *t33_strncpy(char *dst, const char *src, size_t n)
{
	size_t len = strnlen(src, n);

	memcpy(dst, src, len);
	memset(dst + len, 0, n - len);
	return dst;
}

void t33_arch_sync_dma_for_device(phys_addr_t paddr, size_t size, enum dma_data_direction dir)
{
	t33_sync(NULL, paddr, size, dir);
}

void t33_dma_sync_single_for_device(struct device *dev, dma_addr_t addr, size_t size,
				    enum dma_data_direction dir)
{
	t33_sync(dev, addr, size, dir);
}

/* the kernel-side encoder entry the firmware calls only with zeratul_open set */
int VPU_Encoder_SendFrame(int chn, void *frame)
{
	return -ENODEV;
}
