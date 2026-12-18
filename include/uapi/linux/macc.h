/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_MACC_H
#define _UAPI_LINUX_MACC_H

#include <linux/types.h>
#include <linux/ioctl.h>

/* Allwinner F1C100s/F1C200s MACC 2D engine (XRGB8888 only).
 * mode: 0=copy, 1=ROT90 CW, 2=ROT180, 3=ROT90 CCW, 4=FLIP H, 5=FLIP V.
 * src_fd/dst_fd are dma-buf descriptors (e.g. DRM PRIME dumb buffers).
 */
struct macc_job {
	__s32 src_fd;
	__s32 dst_fd;
	__u32 src_width;
	__u32 src_height;
	__u32 mode;
	__u32 status;
	__u64 elapsed_ns;
};

#define MACC_IOC_MAGIC		'm'
#define MACC_IOC_ROTATE		_IOWR(MACC_IOC_MAGIC, 0x01, struct macc_job)

#endif
