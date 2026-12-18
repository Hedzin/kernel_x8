/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SUN4I_X8_H_
#define _SUN4I_X8_H_

#include <linux/types.h>
#include <drm/drm_modes.h>

/*
 * X8 hardware-rotated low-resolution mode.
 *
 * The ILI9806E panel scans out portrait 480x800 timing, while the DRM mode
 * and framebuffers are the logical landscape 320x240.  On every primary
 * plane update sun4i-drm rotates the 320x240 XRGB8888 framebuffer 90 degrees
 * CCW with the MACC engine into an internal 240x320 scanout buffer and lets
 * the display frontend 2x-scale it into 480x640 centred on 480x800.
 */
#define SUN4I_X8_LOGICAL_W	320
#define SUN4I_X8_LOGICAL_H	240
#define SUN4I_X8_PHYS_W		480
#define SUN4I_X8_PHYS_H		800
/* 240x320 rotated frame is 2x-scaled to 480x640 and centred (pillarbox) */
#define SUN4I_X8_OUT_W		480
#define SUN4I_X8_OUT_H		640
#define SUN4I_X8_LAYER_X	0
#define SUN4I_X8_LAYER_Y	((SUN4I_X8_PHYS_H - SUN4I_X8_OUT_H) / 2)
#define SUN4I_X8_LAYER_W	480
#define SUN4I_X8_LAYER_H	640
#define SUN4I_X8_ROT_W		SUN4I_X8_LOGICAL_H	/* 240 */
#define SUN4I_X8_ROT_H		SUN4I_X8_LOGICAL_W	/* 256 */
#define SUN4I_X8_ROT_PITCH	(SUN4I_X8_ROT_W * 4)
#define SUN4I_X8_ROT_SIZE	(SUN4I_X8_ROT_W * SUN4I_X8_ROT_H * 4)

static inline bool sun4i_x8_logical_mode(const struct drm_display_mode *mode)
{
	return mode->hdisplay == SUN4I_X8_LOGICAL_W &&
	       mode->vdisplay == SUN4I_X8_LOGICAL_H;
}

static inline bool sun4i_x8_logical_dimensions(u32 width, u32 height)
{
	return width == SUN4I_X8_LOGICAL_W && height == SUN4I_X8_LOGICAL_H;
}

#endif /* _SUN4I_X8_H_ */
