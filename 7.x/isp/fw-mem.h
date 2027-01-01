/* SPDX-License-Identifier: GPL-2.0 */
/*
 * fw-mem.h - kernel memory for the T32 and T33 ISP firmware, which does not
 * survive a failed allocation
 *
 * It asks for up to 256 KB of contiguous memory at every stream start. Those
 * buffers are reserved when the module loads and parked on free for the next
 * start. Anything smaller is retried, with __GFP_NOFAIL where it may wait and
 * from the emergency reserves where it may not.
 */
#ifndef __ISP_FW_MEM_H__
#define __ISP_FW_MEM_H__

#include <linux/gfp.h>
#include <linux/irqflags.h>
#include <linux/log2.h>
#include <linux/mm.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/vmalloc.h>

#define FW_POOL_MIN	(2 * PAGE_SIZE)
/* one stream start uses 19 blocks of FW_POOL_MIN and more */
#define FW_POOL_SLOTS	32
/* far above any buffer the firmware asks for, so that a bad size cannot loop */
#define FW_NOFAIL_MAX	SZ_2M

static void *fw_pool[FW_POOL_SLOTS];
static DEFINE_SPINLOCK(fw_pool_lock);

static bool fw_pool_put(void *p)
{
	unsigned long flags;
	bool parked = false;
	int i;

	spin_lock_irqsave(&fw_pool_lock, flags);
	for (i = 0; i < FW_POOL_SLOTS && !parked; i++) {
		if (!fw_pool[i]) {
			fw_pool[i] = p;
			parked = true;
		}
	}
	spin_unlock_irqrestore(&fw_pool_lock, flags);

	return parked;
}

/* the smallest parked block of at least size bytes, or of exactly that */
static void *fw_pool_get(size_t size, bool larger)
{
	unsigned long flags;
	int i, best = -1;
	void *p = NULL;

	spin_lock_irqsave(&fw_pool_lock, flags);
	for (i = 0; i < FW_POOL_SLOTS; i++) {
		size_t k = fw_pool[i] ? ksize(fw_pool[i]) : 0;

		if (k < size || (!larger && k != size))
			continue;
		if (best < 0 || k < ksize(fw_pool[best]))
			best = i;
	}
	if (best >= 0) {
		p = fw_pool[best];
		fw_pool[best] = NULL;
	}
	spin_unlock_irqrestore(&fw_pool_lock, flags);

	return p;
}

static void fw_pool_drain(void)
{
	int i;

	for (i = 0; i < FW_POOL_SLOTS; i++) {
		kfree(fw_pool[i]);
		fw_pool[i] = NULL;
	}
}

static int fw_pool_reserve(const size_t *sizes, unsigned int n)
{
	unsigned int i;
	void *p;

	for (i = 0; i < n; i++) {
		p = kmalloc(sizes[i], GFP_KERNEL | __GFP_RETRY_MAYFAIL);
		if (!p || !fw_pool_put(p)) {
			kfree(p);
			fw_pool_drain();
			pr_err("tx-isp: no memory for the %zu byte ISP buffer, not loading\n",
			       sizes[i]);
			return -ENOMEM;
		}
	}
	return 0;
}

static void *fw_kmalloc(size_t s, gfp_t gfp)
{
	bool costly = get_order(s) > PAGE_ALLOC_COSTLY_ORDER;
	size_t size = roundup_pow_of_two(s);
	void *p;

	if (size >= FW_POOL_MIN) {
		p = fw_pool_get(size, false);
		if (p) {
			if (gfp & __GFP_ZERO)
				memset(p, 0, s);
			return p;
		}
	}
	p = kmalloc(s, costly ? gfp | __GFP_RETRY_MAYFAIL : gfp);
	/* another mode asks for other sizes: a bigger reserved block will do */
	if (!p && costly) {
		p = fw_pool_get(s, true);
		if (p && (gfp & __GFP_ZERO))
			memset(p, 0, s);
	}
	/* an atomic request cannot wait, but it can take the last reserves */
	if (!p && !costly)
		p = kmalloc(s, gfp | (gfpflags_allow_blocking(gfp) ?
				      __GFP_NOFAIL : __GFP_MEMALLOC));
	if (!p)
		pr_err("tx-isp: no memory for %zu bytes\n", s);
	return p;
}

static void fw_kfree(void *p)
{
	if (p && ksize(p) >= FW_POOL_MIN && fw_pool_put(p))
		return;
	kfree(p);
}

static void *fw_vmalloc(size_t s)
{
	void *p = s >= PAGE_SIZE ? vmalloc(s) : kmalloc(s, GFP_KERNEL);

	if (!p && s && s <= FW_NOFAIL_MAX && !irqs_disabled())
		p = s >= PAGE_SIZE ? __vmalloc(s, GFP_KERNEL | __GFP_NOFAIL) :
				     kmalloc(s, GFP_KERNEL | __GFP_NOFAIL);
	return p;
}

#endif
