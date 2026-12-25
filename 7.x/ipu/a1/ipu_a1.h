/* SPDX-License-Identifier: GPL-2.0 */
/*
 * A1 IPU: the /dev/ipu interface libimp 1.7.0 uses, the registers of the
 * block and the words of its descriptors.
 *
 * Where this comes from: the register names are the ones the vendor driver
 * prints when a job times out, the descriptor words are what libimp and the
 * vendor's frame buffer path write for each operation, and the values were
 * checked against the block itself on an A1N (copy, fill, scale, convert,
 * mirror, flip, blend, compress) and against an emulation of it. Fields not
 * listed here were not found out.
 */
#ifndef IPU_A1_H
#define IPU_A1_H

#include <linux/ioctl.h>
#include <linux/types.h>

/* ---- /dev/ipu ----------------------------------------------------------- */

#define IPU_MAGIC		'I'

/* devid of a job: who queued it */
#define IPU_DEV_TDE		0
#define IPU_DEV_VDEC		1
#define IPU_DEV_JPEG		2
#define IPU_DEV_REGION		3
#define IPU_DEV_FB		0xf	/* in-kernel: ipu_start_job() for the frame buffer */

/* 28 bytes in both directions */
struct ipu_job {
	__u32 devid;
	__u32 cookie;		/* libimp's own pointer, handed back untouched */
	__u32 vaddr;		/* libimp's virtual address of the node, untouched */
	__u32 chain;		/* bus address of the first descriptor */
	__u32 size;		/* bytes of the node, informational */
	__u32 timeout_ms;	/* informational */
	__u32 failed;		/* returned: 1 if the job was dropped after a timeout */
};

#define IPU_NSCALER_MAX		16
#define IPU_SCALER_SLOT		0x2040	/* bytes of one coefficient table */

struct ipu_scaler_cfg {
	__u32 count;
	__u32 thr[IPU_NSCALER_MAX];	/* thr[i + 1] bounds table i, thr[0] is not compared */
	__u32 table;			/* bus address of count * IPU_SCALER_SLOT bytes */
};

#define IPU_NREGS_INFO		100	/* words at 0x1040 */

struct ipu_info {
	__u32 count;
	__u32 regs[IPU_NREGS_INFO];
};

struct ipu_dma_copy {
	__u32 src;
	__u32 dst;
	__u32 len;
};

/* the sizes in the numbers are the vendor's; GET_INFO copies sizeof(struct ipu_info) */
#define IPU_IOC_LISTEN		_IOWR(IPU_MAGIC, 0, __u32)
#define IPU_IOC_GET_RESULT	_IOWR(IPU_MAGIC, 1, struct ipu_job)
#define IPU_IOC_SUBMIT		_IOWR(IPU_MAGIC, 2, struct ipu_job)
#define IPU_IOC_GET_INFO	_IOWR(IPU_MAGIC, 3, __u32)
#define IPU_IOC_SET_SCALER	_IOW(IPU_MAGIC, 4, struct ipu_scaler_cfg)
#define IPU_IOC_DMA_COPY	_IOW(IPU_MAGIC, 5, struct ipu_dma_copy)

/* ---- registers ---------------------------------------------------------- */

#define IPU_VERSION		0x00
#define IPU_CHAIN_GO		0x10
#define IPU_CHAIN_ADDR		0x14
#define IPU_STATUS		0x20
#define IPU_STATUS_CLR		0x24
#define IPU_STATUS_MASK		0x2c
#define IPU_RESET		0x40

#define IPU_STATUS_DONE		BIT(0)

#define IIP_KICK		0x1010
#define IIP_STATUS		0x1014
#define IIP_STATUS_CLR		0x1018
#define IIP_MASK		0x101c
#define IIP_JOBRST		0x1020
#define IIP_RESET		0x1024
#define IIP_BASE		0x1040		/* first job register */
#define IIP_END			0x11d0		/* end of the register file */

#define IIP_ERR_TRY		BIT(1)
#define IIP_ERR_TIMEOUT		BIT(2)
#define IIP_ERR_COMPRESS	BIT(3)

#define IIP_BK			0x1040
#define IIP_FG			0x1060
#define IIP_MK			0x1080
#define IIP_OT			0x10a0
#define IIP_CLIP		0x10c0
#define IIP_CSC			0x10d0
#define IIP_OSD			0x1108
#define IIP_SCALER		0x1110
#define IIP_CP			0x1140
#define IIP_CP_ADDR		0x1150
#define IIP_CP_RESULT		0x1170		/* nine words after a compress job */

/* plane block word offsets (bytes) */
#define DMA_SIZE		0x00
#define DMA_ADDR		0x04
#define DMA_ADDR_UV		0x08
#define DMA_STRIDE		0x0c
#define DMA_INFO		0x10
#define DMA_INFO2		0x14
#define DMA_INFO3		0x18

#define DMA_INFO_ENABLE		BIT(31)
#define DMA_INFO_CONST		BIT(25)		/* foreground is the colour in INFO3 */
#define DMA_INFO_TYPE(i)	(((i) >> 16) & 0xf)

/* pixel types */
enum {
	IPU_T_RGB888, IPU_T_RGB565, IPU_T_RGB555, IPU_T_RGB444,
	IPU_T_ARGB8888, IPU_T_ARGB8565, IPU_T_ARGB1555, IPU_T_ARGB4444,
	IPU_T_NV12, IPU_T_NV21, IPU_T_NV16, IPU_T_NV61,
};

/* descriptor: four header words, then register writes */
#define DESC_HDR_WORDS		4
#define DESC_NEXT_NONE		0xffffffffu
#define DESC_SCALER_EN		(BIT(4) | BIT(5))	/* both set together by every writer */
#define DESC_CMD(reg, n)	(((n) << 16) | (reg))

/* ---- in-kernel interface -------------------------------------------------- */

/* what the frame buffer module hands ipu_start_job(): a surface */
struct a1_ipu_buf {
	__u32 width, height, stride, format, phys, virt, size;
};

#ifdef __KERNEL__
int ipu_start_job(struct a1_ipu_buf *src, struct a1_ipu_buf *dst, __u32 *mode);
#endif

#endif
