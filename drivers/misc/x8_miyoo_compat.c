// SPDX-License-Identifier: GPL-2.0
/*
 * X8: minimal compatibility devices for MiyooCFW userspace.
 *
 * MiyooCFW GMenu2X, daemon and miyooctl talk to private character devices of
 * the Miyoo kernel: /dev/miyoo_snd (volume/jack ioctls), /dev/miyoo_kbd
 * (keypad layout/hotkey settings) and /dev/miyoo_fb0 (panel TEFIX tuning).
 * On X8 the hardware differs (upstream sun4i-codec, x8-input, DRM panel), so
 * this driver provides ABI-compatible nodes and maps what is meaningful:
 *  - miyoo_snd volume 0..9 -> F1C100s output mixer HP volume (vol*6);
 *  - jack/TV jack -> false;
 *  - kbd layout/versions and fb0 TEFIX are stored but have no hardware effect.
 */
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/ioctl.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/sun4i_codec.h>
#include <linux/uaccess.h>
#include <linux/x8_miyoo_compat.h>

#define MIYOO_SND_SET_VOLUME	_IOWR(0x100, 0, unsigned long)
#define MIYOO_SND_GET_VOLUME	_IOWR(0x101, 0, unsigned long)
#define MIYOO_SND_JACK_STATUS	_IOWR(0x102, 0, unsigned long)
#define MIYOO_TV_JACK_STATUS	_IOWR(0x103, 0, unsigned long)

#define MIYOO_KBD_GET_HOTKEY	_IOWR(0x100, 0, unsigned long)
#define MIYOO_KBD_SET_HOTKEY	_IOWR(0x106, 0, unsigned long)
#define MIYOO_KBD_SET_VER	_IOWR(0x101, 0, unsigned long)
#define MIYOO_KBD_GET_VER	_IOWR(0x104, 0, unsigned long)
#define MIYOO_LAY_SET_VER	_IOWR(0x103, 0, unsigned long)
#define MIYOO_LAY_GET_VER	_IOWR(0x105, 0, unsigned long)
#define MIYOO_KBD_LOCK_KEY	_IOWR(0x102, 0, unsigned long)

#define MIYOO_FB0_PUT_OSD	_IOWR(0x100, 0, unsigned long)
#define MIYOO_FB0_SET_MODE	_IOWR(0x101, 0, unsigned long)
#define MIYOO_FB0_GET_VER	_IOWR(0x102, 0, unsigned long)
#define MIYOO_FB0_SET_FLIP	_IOWR(0x103, 0, unsigned long)
#define MIYOO_FB0_SET_FPBP	_IOWR(0x104, 0, unsigned long)
#define MIYOO_FB0_GET_FPBP	_IOWR(0x105, 0, unsigned long)
#define MIYOO_FB0_SET_TEFIX	_IOWR(0x106, 0, unsigned long)
#define MIYOO_FB0_GET_TEFIX	_IOWR(0x107, 0, unsigned long)

static DEFINE_MUTEX(miyoo_compat_lock);
static unsigned long miyoo_volume = 5;
static unsigned long miyoo_kbd_ver;
static unsigned long miyoo_layout = 1;
static unsigned long miyoo_hotkey;
static bool miyoo_hotkey_custom;
static unsigned long miyoo_lockkey;
static unsigned long miyoo_tefix;

void x8_miyoo_hotkey_report(unsigned int code)
{
	if (!code)
		return;

	mutex_lock(&miyoo_compat_lock);
	if (miyoo_hotkey_custom)
		miyoo_hotkey = code;
	mutex_unlock(&miyoo_compat_lock);
}

void x8_miyoo_volume_step(int delta)
{
	unsigned long vol;

	mutex_lock(&miyoo_compat_lock);
	vol = miyoo_volume;
	if (delta > 0) {
		if (vol < 9)
			vol++;
	} else if (delta < 0) {
		if (vol > 0)
			vol--;
	}
	miyoo_volume = vol;
	mutex_unlock(&miyoo_compat_lock);

	sun4i_codec_suniv_set_hp_volume(vol);
}

static long miyoo_snd_ioctl(struct file *file, unsigned int cmd,
			    unsigned long arg)
{
	unsigned long val = 0;
	int ret;

	switch (cmd) {
	case MIYOO_SND_SET_VOLUME:
		mutex_lock(&miyoo_compat_lock);
		miyoo_volume = min_t(unsigned long, arg, 9);
		mutex_unlock(&miyoo_compat_lock);
		ret = sun4i_codec_suniv_set_hp_volume(miyoo_volume);
		if (ret == -ENODEV)
			ret = 0; /* codec not probed yet: keep stored value */
		return ret;
	case MIYOO_SND_GET_VOLUME:
		mutex_lock(&miyoo_compat_lock);
		val = miyoo_volume;
		mutex_unlock(&miyoo_compat_lock);
		return put_user(val, (unsigned long __user *)arg) ? -EFAULT : 0;
	case MIYOO_SND_JACK_STATUS:
	case MIYOO_TV_JACK_STATUS:
		/* No jack/TV detect wiring exposed yet. */
		return put_user((bool)false, (bool __user *)arg) ? -EFAULT : 0;
	default:
		return 0;
	}
}

static long miyoo_kbd_ioctl(struct file *file, unsigned int cmd,
			    unsigned long arg)
{
	unsigned long val;

	switch (cmd) {
	case MIYOO_KBD_GET_HOTKEY:
		mutex_lock(&miyoo_compat_lock);
		val = miyoo_hotkey;
		miyoo_hotkey = 0;
		mutex_unlock(&miyoo_compat_lock);
		return put_user(val, (unsigned long __user *)arg) ? -EFAULT : 0;
	case MIYOO_KBD_SET_HOTKEY:
		mutex_lock(&miyoo_compat_lock);
		miyoo_hotkey_custom = arg != 0;
		if (!miyoo_hotkey_custom)
			miyoo_hotkey = 0;
		mutex_unlock(&miyoo_compat_lock);
		return 0;
	case MIYOO_KBD_SET_VER:
		mutex_lock(&miyoo_compat_lock);
		miyoo_kbd_ver = arg;
		mutex_unlock(&miyoo_compat_lock);
		return 0;
	case MIYOO_KBD_GET_VER:
		mutex_lock(&miyoo_compat_lock);
		val = miyoo_kbd_ver;
		mutex_unlock(&miyoo_compat_lock);
		return put_user(val, (unsigned long __user *)arg) ? -EFAULT : 0;
	case MIYOO_LAY_SET_VER:
		mutex_lock(&miyoo_compat_lock);
		miyoo_layout = arg;
		mutex_unlock(&miyoo_compat_lock);
		return 0;
	case MIYOO_LAY_GET_VER:
		mutex_lock(&miyoo_compat_lock);
		val = miyoo_layout;
		mutex_unlock(&miyoo_compat_lock);
		return put_user(val, (unsigned long __user *)arg) ? -EFAULT : 0;
	case MIYOO_KBD_LOCK_KEY:
		mutex_lock(&miyoo_compat_lock);
		miyoo_lockkey = arg;
		mutex_unlock(&miyoo_compat_lock);
		return 0;
	default:
		return 0;
	}
}

static long miyoo_fb0_ioctl(struct file *file, unsigned int cmd,
			    unsigned long arg)
{
	unsigned long val;

	switch (cmd) {
	case MIYOO_FB0_SET_TEFIX:
		mutex_lock(&miyoo_compat_lock);
		miyoo_tefix = arg;
		mutex_unlock(&miyoo_compat_lock);
		return 0;
	case MIYOO_FB0_GET_TEFIX:
		mutex_lock(&miyoo_compat_lock);
		val = miyoo_tefix;
		mutex_unlock(&miyoo_compat_lock);
		return put_user(val, (unsigned long __user *)arg) ? -EFAULT : 0;
	case MIYOO_FB0_GET_VER:
		/* Old Miyoo fb driver: daemon uses the sysfs blink path. */
		return put_user(0UL, (unsigned long __user *)arg) ? -EFAULT : 0;
	case MIYOO_FB0_PUT_OSD:
	case MIYOO_FB0_SET_MODE:
	case MIYOO_FB0_SET_FLIP:
	case MIYOO_FB0_SET_FPBP:
	case MIYOO_FB0_GET_FPBP:
	default:
		/* No-op for compatibility; DRM owns the display on X8. */
		return 0;
	}
}

static const struct file_operations miyoo_snd_fops = {
	.owner		= THIS_MODULE,
	.unlocked_ioctl	= miyoo_snd_ioctl,
	.llseek		= noop_llseek,
};
static const struct file_operations miyoo_kbd_fops = {
	.owner		= THIS_MODULE,
	.unlocked_ioctl	= miyoo_kbd_ioctl,
	.llseek		= noop_llseek,
};
static const struct file_operations miyoo_fb0_fops = {
	.owner		= THIS_MODULE,
	.unlocked_ioctl	= miyoo_fb0_ioctl,
	.llseek		= noop_llseek,
};

static struct miscdevice miyoo_snd_misc = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "miyoo_snd",
	.fops	= &miyoo_snd_fops,
	.mode	= 0666,
};
static struct miscdevice miyoo_kbd_misc = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "miyoo_kbd",
	.fops	= &miyoo_kbd_fops,
	.mode	= 0666,
};
static struct miscdevice miyoo_fb0_misc = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "miyoo_fb0",
	.fops	= &miyoo_fb0_fops,
	.mode	= 0666,
};

static int __init x8_miyoo_compat_init(void)
{
	int ret;

	ret = misc_register(&miyoo_snd_misc);
	if (ret)
		return ret;
	ret = misc_register(&miyoo_kbd_misc);
	if (ret)
		goto err_snd;
	ret = misc_register(&miyoo_fb0_misc);
	if (ret)
		goto err_kbd;

	pr_info("x8-miyoo-compat: /dev/miyoo_snd, /dev/miyoo_kbd, /dev/miyoo_fb0\n");
	return 0;

err_kbd:
	misc_deregister(&miyoo_kbd_misc);
err_snd:
	misc_deregister(&miyoo_snd_misc);
	return ret;
}

static void __exit x8_miyoo_compat_exit(void)
{
	misc_deregister(&miyoo_fb0_misc);
	misc_deregister(&miyoo_kbd_misc);
	misc_deregister(&miyoo_snd_misc);
}

module_init(x8_miyoo_compat_init);
module_exit(x8_miyoo_compat_exit);
MODULE_DESCRIPTION("X8 MiyooCFW userspace compatibility devices");
MODULE_LICENSE("GPL");
