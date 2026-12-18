/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_SUNIV_MACC_H
#define _LINUX_SUNIV_MACC_H

#include <linux/errno.h>
#include <linux/types.h>

/* Rotation modes, same encoding as the /dev/macc uAPI. */
#define MACC_MODE_COPY		0
#define MACC_MODE_ROT90_CW	1
#define MACC_MODE_ROT180	2
#define MACC_MODE_ROT90_CCW	3
#define MACC_MODE_FLIP_H	4
#define MACC_MODE_FLIP_V	5

#ifdef CONFIG_SUNIV_MACC
int macc_kernel_rotate(dma_addr_t src_pa, dma_addr_t dst_pa,
		       u32 width, u32 height, u32 mode, u32 *status);
#else
static inline int macc_kernel_rotate(dma_addr_t src_pa, dma_addr_t dst_pa,
				     u32 width, u32 height, u32 mode, u32 *status)
{
	return -ENODEV;
}
#endif

#endif /* _LINUX_SUNIV_MACC_H */
