// SPDX-License-Identifier: GPL-2.0
/*
 * txx-funcs.c - translators for the T32 ISP firmware's 4.4 kernel calls
 *
 * Two kinds of entry point live here: the private_* entry points of tx-isp-abi.c
 * that need more than a one-line wrapper (vfs, kmalloc, dma), and
 * the t32_*_44 functions the Kbuild redirects the firmware's direct imports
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

/*
 * The firmware is the 5.15 build, so the gfp masks it passes (GFP_KERNEL is
 * 0xcc0) already use 7.x's bit layout. Translating them as 4.4 masks kept
 * only __GFP_IO | __GFP_FS: no reclaim, no compaction, and the order-6 ISP
 * buffers failed on a restart once memory was fragmented, which the
 * firmware does not survive.
 */
#define GFP_5X_ATOMIC	0x200u

static gfp_t t32_gfp(gfp_t gfp)
{
	return gfp & __GFP_BITS_MASK & ~GFP_5X_ATOMIC;
}

unsigned long t32_jiffies_from_44(unsigned long j)
{
	return DIV_ROUND_UP(j * HZ, 100);
}

/*
 * The firmware kmalloc()s physically contiguous buffers of up to 256 KB on
 * every stream start, programs their addresses into the ISP and ignores
 * most failures. A raptor restart frees and reallocates them, and once
 * memory is fragmented the second allocation fails and the firmware oopses.
 * Large blocks are therefore parked on free and handed back to the next
 * allocation of the same size class.
 */
#define T32_POOL_MIN	(2 * PAGE_SIZE)
/* one stream start uses 19 blocks of T32_POOL_MIN and more */
#define T32_POOL_SLOTS	32

static void *t32_pool[T32_POOL_SLOTS];
static DEFINE_SPINLOCK(t32_pool_lock);

void *t32_priv_kmalloc(size_t s, gfp_t gfp)
{
	gfp_t f = t32_gfp(gfp);
	void *addr = NULL;
	int i;

	if (roundup_pow_of_two(s) >= T32_POOL_MIN) {
		size_t cls = roundup_pow_of_two(s);

		spin_lock(&t32_pool_lock);
		for (i = 0; i < T32_POOL_SLOTS; i++) {
			if (t32_pool[i] && ksize(t32_pool[i]) == cls) {
				addr = t32_pool[i];
				t32_pool[i] = NULL;
				break;
			}
		}
		spin_unlock(&t32_pool_lock);
		if (addr) {
			if (f & __GFP_ZERO)
				memset(addr, 0, s);
			return addr;
		}
		addr = kmalloc(s, f | __GFP_RETRY_MAYFAIL);
	} else {
		addr = kmalloc(s, f);
	}

	if (!addr)
		pr_err("%s: kmalloc(%zu) failed\n", __func__, s);
	return addr;
}

void t32_priv_kfree(void *p)
{
	int i;

	if (p && ksize(p) >= T32_POOL_MIN) {
		spin_lock(&t32_pool_lock);
		for (i = 0; i < T32_POOL_SLOTS; i++) {
			if (!t32_pool[i]) {
				t32_pool[i] = p;
				spin_unlock(&t32_pool_lock);
				return;
			}
		}
		spin_unlock(&t32_pool_lock);
	}
	kfree(p);
}

void t32_pool_drain(void)
{
	int i;

	for (i = 0; i < T32_POOL_SLOTS; i++) {
		kfree(t32_pool[i]);
		t32_pool[i] = NULL;
	}
}

/*
 * The firmware inlines kmalloc() of constant sizes as
 * kmem_cache_alloc(kmalloc_caches[idx], gfp) with 3.10's array of
 * 1 << idx byte caches. 7.x has a 2-D array of caches that it does not
 * export in a usable shape, so the array is ours and its "caches" are the
 * sizes; t32_kmem_cache_alloc_44() turns them back into kmalloc().
 */
void *t32_kmalloc_caches[14] = {
	[3] = (void *)8, [4] = (void *)16, [5] = (void *)32, [6] = (void *)64,
	[7] = (void *)128, [8] = (void *)256, [9] = (void *)512,
	[10] = (void *)1024, [11] = (void *)2048, [12] = (void *)4096,
	[13] = (void *)8192,
};

void *t32_kmem_cache_alloc_44(void *cache, gfp_t gfp)
{
	return kmalloc((unsigned long)cache, t32_gfp(gfp));
}

/* targets of the objcopy --redefine-sym rewrites in the Kbuild */

static struct class *t32_classes[4];
static DEFINE_MUTEX(t32_class_lock);

/* 7.x dropped the owner and key arguments */
struct class *t32_class_create_44(struct module *owner, const char *name,
				   struct lock_class_key *key)
{
	struct class *c = class_create(name);
	int i;

	if (IS_ERR(c))
		return c;
	mutex_lock(&t32_class_lock);
	for (i = 0; i < ARRAY_SIZE(t32_classes); i++) {
		if (!t32_classes[i]) {
			t32_classes[i] = c;
			break;
		}
	}
	mutex_unlock(&t32_class_lock);
	return c;
}

static bool t32_class_take(struct class *c, bool drop)
{
	bool live = false;
	int i;

	mutex_lock(&t32_class_lock);
	for (i = 0; i < ARRAY_SIZE(t32_classes); i++) {
		if (c && t32_classes[i] == c) {
			live = true;
			if (drop)
				t32_classes[i] = NULL;
		}
	}
	mutex_unlock(&t32_class_lock);
	return live;
}

/* the firmware's tuning-node teardown runs twice (see t32_cdev_del_44) */
void t32_class_destroy_44(struct class *c)
{
	if (t32_class_take(c, true))
		class_destroy(c);
}

void t32_device_destroy_44(struct class *c, dev_t devt)
{
	if (t32_class_take(c, false))
		device_destroy(c, devt);
}

/* dev is the address of the firmware's own struct device */
void *t32_dev_get_drvdata_44(const struct device *dev)
{
	return t32_dev_get_drvdata(dev);
}

/* 4.4's PDE_DATA(inode): the firmware's data behind tx-isp-twin.c's proc entry */
void *t32_pde_data_44(const struct inode *inode)
{
	return t32_proc_data(inode);
}

/* the firmware inlines might_fault()/might_sleep() into its user copies */
void t32_might_sleep_44(const char *file, int line, int preempt_offset)
{
}

/* the firmware inlines preempt_enable(); this kernel is not preemptible */
void t32_preempt_schedule_44(void)
{
	schedule();
}

signed long t32_schedule_timeout_44(signed long timeout)
{
	if (timeout > 0 && timeout != MAX_SCHEDULE_TIMEOUT)
		timeout = t32_jiffies_from_44(timeout);
	return schedule_timeout(timeout);
}

/*
 * 3.10's seq_printf() returned 0 on success and -1 on overflow, and the
 * firmware's show() callbacks add those results up as their status. 7.x
 * returns void.
 */
int t32_seq_printf_44(void *twin, const char *fmt, ...)
{
	struct seq_file *m = t32_seq_real(twin);
	va_list args;

	va_start(args, fmt);
	seq_vprintf(m, fmt, args);
	va_end(args);
	return seq_has_overflowed(m) ? -1 : 0;
}

/* ---- net ---- */
struct net *t32_priv_get_init_net(void)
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
static void t32_sync(struct device *dev, phys_addr_t paddr, size_t size,
		     enum dma_data_direction dir)
{
	rmem_cache_sync_for_device(t32_any_dev(), paddr, size, dir);
}

void t32_priv_dma_cache_sync(struct device *dev, void *vaddr, size_t size,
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
				t32_sync(dev, page_to_phys(pg) +
					 offset_in_page(va + off), chunk, dir);
		}
		return;
	}
	if (va >= CKSEG0 && va < CKSEG2)
		t32_sync(dev, CPHYSADDR(va), size, dir);
}

/* weak hook the firmware calls with a physical address */
void private_dma_sync_single_for_device(struct device *dev, dma_addr_t addr,
					size_t size, enum dma_data_direction dir)
{
	t32_sync(dev, addr, size, dir);
}

/*
 * ---- clocks ------------------------------------------------------------------
 *
 * ispcore_set_clk_parent() asks for "mpll"/"sclka" and re-parents the ISP
 * clock. Parents are chosen by the CGU driver when it sets the rate, and the
 * names are not registered as clkdev aliases, so a missing parent is not an
 * error and the re-parenting is a no-op.
 */
struct clk *t32_clk_get_44(struct device *dev, const char *id)
{
	/* a firmware-owned dev would be read past the end of its object */
	return clk_get(NULL, id);
}

int t32_clk_set_parent_44(struct clk *clk, struct clk *parent)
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

void __iomem *t32_ioremap_prot_44(phys_addr_t phys, unsigned long size, unsigned long flags)
{
	if ((flags & PROT515_CACHE_MASK) == PROT515_CACHABLE)
		return ioremap_cache(phys, size);
	return ioremap(phys, size);
}

int t32_single_open_44(struct file *twin, int (*show)(struct seq_file *, void *), void *data)
{
	return t32_single_open_size(twin, show, data, 0);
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

static void t32_work_reset(struct work_struct *work)
{
	unsigned long data = atomic_long_read(&work->data);

	if (data == WORK44_NO_POOL || data == WORK515_NO_POOL)
		atomic_long_set(&work->data, (unsigned long)WORK_STRUCT_NO_POOL);
}

bool t32_queue_work_44(struct work_struct *work)
{
	t32_work_reset(work);
	return queue_work(system_wq, work);
}

bool t32_queue_work_on_44(int cpu, struct workqueue_struct *wq, struct work_struct *work)
{
	t32_work_reset(work);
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
extern struct tx_isp_subdev_sensor_ops t32_ispcore_sensor_ops;

static struct work_struct * const t32_frame_works[] = {
	&fs_work0, &fs_work1, &fs_work2, &fs_work3,
	&fd_work0, &fd_work1, &fd_work2, &fd_work3,
};

static int (*t32_fw_sync_sensor_attr)(struct tx_isp_subdev *sd, void *arg);

static int t32_sync_sensor_attr(struct tx_isp_subdev *sd, void *arg)
{
	int i;

	if (!arg) {
		for (i = 0; i < ARRAY_SIZE(t32_frame_works); i++) {
			t32_work_reset(t32_frame_works[i]);
			cancel_work_sync(t32_frame_works[i]);
		}
	}
	return t32_fw_sync_sensor_attr(sd, arg);
}

void t32_frame_works_init(void)
{
	t32_fw_sync_sensor_attr = t32_ispcore_sensor_ops.sync_sensor_attr;
	t32_ispcore_sensor_ops.sync_sensor_attr = t32_sync_sensor_attr;
}

/* the vendor kernel's rmem carve-out, which the firmware range-checks buffers against */
unsigned long t32_rmem_base;
unsigned long t32_rmem_size;


char *t32_strncpy(char *dst, const char *src, size_t n)
{
	size_t len = strnlen(src, n);

	memcpy(dst, src, len);
	memset(dst + len, 0, n - len);
	return dst;
}

void t32_arch_sync_dma_for_device(phys_addr_t paddr, size_t size, enum dma_data_direction dir)
{
	t32_sync(NULL, paddr, size, dir);
}

void t32_dma_sync_single_for_device(struct device *dev, dma_addr_t addr, size_t size,
				    enum dma_data_direction dir)
{
	t32_sync(dev, addr, size, dir);
}

/* the kernel-side encoder entry the firmware calls only with zeratul_open set */
int VPU_Encoder_SendFrame(int chn, void *frame)
{
	return -ENODEV;
}
