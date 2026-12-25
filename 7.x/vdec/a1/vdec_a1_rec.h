/* SPDX-License-Identifier: GPL-2.0 */
#ifndef VDEC_A1_REC_H
#define VDEC_A1_REC_H

#include <linux/types.h>

struct device;
struct vdec_rec;

struct vdec_rec *vdec_rec_init(struct device *dev);
void vdec_rec_commands(struct vdec_rec *rec, unsigned int id, const u32 *words, u32 size);
void vdec_rec_done(struct vdec_rec *rec, unsigned int id, unsigned int result,
		   const void *status, u32 size);

#endif
