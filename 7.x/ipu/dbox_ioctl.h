/* SPDX-License-Identifier: GPL-2.0 */
/*
 * User ABI of /dev/dbox, byte-identical to the vendor jz_dbox driver
 * (T40 and T41 SDKs, 4.4.94): libimp builds these structures itself.
 */
#ifndef _DBOX_IOCTL_H_
#define _DBOX_IOCTL_H_

#include <linux/ioctl.h>
#include <linux/types.h>

#define DBOX_MAX_BOXES		24

struct dbox_ram {
	__u32 box_x;
	__u32 box_y;
	__u32 box_w;
	__u32 box_h;
	__u32 line_w;
	__u32 line_l;
	__u32 box_mode;
	__u32 color_mode;
};

struct dbox_param {
	__u32 box_pbuf;
	__u32 img_w;
	__u32 img_h;
	__u32 boxs_num;
	__u32 is_rgba;
	struct dbox_ram ram_para[DBOX_MAX_BOXES];
};

/* struct dbox_buf_info of the vendor driver: vaddr_alloc is a kernel pointer */
struct dbox_buf_info {
	__u32 vaddr_alloc;
	__u32 paddr;
	__u32 paddr_align;
	__u32 size;
};

/* addr is a user pointer (4 bytes on o32) */
struct dbox_flush_cache_para {
	__u32 addr;
	__u32 size;
};

#define JZDBOX_IOC_MAGIC	'X'
#define IOCTL_DBOX_START	_IO(JZDBOX_IOC_MAGIC, 106)
#define IOCTL_DBOX_RES_PBUFF	_IO(JZDBOX_IOC_MAGIC, 114)
#define IOCTL_DBOX_GET_PBUFF	_IO(JZDBOX_IOC_MAGIC, 115)
#define IOCTL_DBOX_BUF_LOCK	_IO(JZDBOX_IOC_MAGIC, 116)
#define IOCTL_DBOX_BUF_UNLOCK	_IO(JZDBOX_IOC_MAGIC, 117)
#define IOCTL_DBOX_BUF_FLUSH_CACHE _IO(JZDBOX_IOC_MAGIC, 118)

#endif
