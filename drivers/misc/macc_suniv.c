// SPDX-License-Identifier: GPL-2.0
/*
 * Allwinner suniv (F1C100s/F1C200s) MACC 2D rotation engine driver.
 *
 * The block lives at 0x01c0e000 ("Media ACCelerate"), runs from PLL_VE,
 * needs the VE internal SRAM mapped to it, and only processes XRGB8888
 * (32 bpp) buffers.  Register sequence reverse engineered from ePOS mp.drv.
 */

#include <linux/clk.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/reset.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/macc.h>
#include <linux/suniv_macc.h>

#define MACC_REG_BASE		0x1000
#define MACC_PHYS_CCM		0x01c20000
#define MACC_PHYS_SRAMC		0x01c00000
#define MACC_CCM_SIZE		0x400
#define MACC_SRAMC_SIZE		0x30

#define MACC_REG_MODE		0x000
#define MACC_REG_CTRL		0x1c
#define MACC_REG_IRQ_EN		0x114
#define MACC_REG_START		0x118
#define MACC_REG_STAT		0x11c
#define MACC_REG_SRC_LO		0x148
#define MACC_REG_SRC_HI		0x14c
#define MACC_REG_DST_LO		0x1cc
#define MACC_REG_DST_HI		0x1d0
#define MACC_REG_SIZE		0x1b8
#define MACC_REG_FMT		0x1d4

#define MACC_MODE_MAX		5
#define MACC_MAX_DIM		4096
#define MACC_TIMEOUT_MS		200
#define MACC_IRQ_DONE		BIT(3)
#define MACC_IRQ_EN_DONE	BIT(6)

struct macc_dev {
	struct device *dev;
	void __iomem *base;
	void __iomem *ccm;
	void __iomem *sramc;
	struct clk *clk_bus;
	struct clk *clk_mod;
	struct clk *clk_ram;
	struct clk *clk_pll;
	struct reset_control *rst;
	struct mutex lock;
	struct completion done;
	int irq;
};

struct macc_import {
	struct dma_buf *dmabuf;
	struct dma_buf_attachment *attach;
	struct sg_table *sgt;
	enum dma_data_direction dir;
	dma_addr_t pa;
	size_t size;
};

static struct macc_dev *macc_dev;

static int macc_import_contig(struct device *dev, int fd,
			      enum dma_data_direction dir,
			      struct macc_import *im)
{
	struct scatterlist *sg;
	dma_addr_t base = 0, next = 0;
	size_t total = 0;
	int i, ret;

	memset(im, 0, sizeof(*im));
	im->dir = dir;
	if (fd < 0)
		return -EBADF;

	im->dmabuf = dma_buf_get(fd);
	if (IS_ERR(im->dmabuf))
		return PTR_ERR(im->dmabuf);

	im->size = im->dmabuf->size;
	im->attach = dma_buf_attach(im->dmabuf, dev);
	if (IS_ERR(im->attach)) {
		ret = PTR_ERR(im->attach);
		im->attach = NULL;
		goto err_put;
	}

	im->sgt = dma_buf_map_attachment_unlocked(im->attach, dir);
	if (IS_ERR(im->sgt)) {
		ret = PTR_ERR(im->sgt);
		im->sgt = NULL;
		goto err_detach;
	}

	for_each_sg(im->sgt->sgl, sg, im->sgt->nents, i) {
		dma_addr_t addr = sg_dma_address(sg);
		size_t len = sg_dma_len(sg);

		if (!addr)
			addr = sg_phys(sg);
		if (!len)
			len = sg->length;
		if (!base) {
			base = addr;
			next = addr + len;
		} else {
			if (addr != next) {
				dev_err(dev, "dma-buf fd %d is not physically contiguous\n", fd);
				ret = -EINVAL;
				goto err_unmap;
			}
			next += len;
		}
		total += len;
	}
	if (!base || total < im->size) {
		ret = -EINVAL;
		goto err_unmap;
	}
	im->pa = base;
	return 0;

err_unmap:
	dma_buf_unmap_attachment_unlocked(im->attach, im->sgt, dir);
err_detach:
	dma_buf_detach(im->dmabuf, im->attach);
err_put:
	dma_buf_put(im->dmabuf);
	memset(im, 0, sizeof(*im));
	return ret;
}

static void macc_release_import(struct macc_import *im)
{
	if (!im->dmabuf)
		return;
	dma_buf_unmap_attachment_unlocked(im->attach, im->sgt, im->dir);
	dma_buf_detach(im->dmabuf, im->attach);
	dma_buf_put(im->dmabuf);
	memset(im, 0, sizeof(*im));
}

static int macc_hw_init(struct macc_dev *mdev)
{
	u32 v;
	int i;

	/* PLL_VE: integer mode 210 MHz (N=70, M=8, bits proven on hardware) */
	v = readl(mdev->ccm + 0x18);
	dev_info(mdev->dev, "PLL_VE before: %08x rate=%lu\n", v,
		 clk_get_rate(mdev->clk_pll));
	if (clk_set_rate(mdev->clk_pll, 210000000))
		dev_warn(mdev->dev, "clk_set_rate(pll-ve, 210MHz) failed\n");
	writel(0x82004507, mdev->ccm + 0x18);
	for (i = 0; i < 1000; i++) {
		v = readl(mdev->ccm + 0x18);
		if (v & BIT(28))
			break;
		udelay(10);
	}
	dev_info(mdev->dev, "PLL_VE after: %08x lock=%d rate=%lu\n", v,
		 !!(v & BIT(28)), clk_get_rate(mdev->clk_pll));
	if (!(v & BIT(28)))
		return -ETIMEDOUT;

	/* Reset VE and map internal SRAM to MACC (cedar_ve.c sequence). */
	reset_control_assert(mdev->rst);
	msleep(3);
	reset_control_deassert(mdev->rst);
	msleep(3);

	v = readl(mdev->sramc + 0x00);
	writel((v & BIT(31)) | 0x7fffffffu, mdev->sramc + 0x00);
	v = readl(mdev->sramc + 0x04);
	writel(v & ~(BIT(24) | BIT(28)), mdev->sramc + 0x04);

	/* MACC mode/module select + channel-0 DRAM port. */
	v = readl(mdev->base + MACC_REG_MODE);
	writel((v & ~0xfu) | 0x20000u, mdev->base + MACC_REG_MODE);
	/* Mask all channel interrupts, clear pending W1C status bits. */
	v = readl(mdev->base + MACC_REG_IRQ_EN);
	writel(v & ~0x78u, mdev->base + MACC_REG_IRQ_EN);
	v = readl(mdev->base + MACC_REG_STAT);
	writel(v | 0xfu, mdev->base + MACC_REG_STAT);

	v = readl(mdev->base + MACC_REG_CTRL);
	writel(v & ~BIT(10), mdev->base + MACC_REG_CTRL);
	v = readl(mdev->base + MACC_REG_CTRL);
	writel(v | BIT(9), mdev->base + MACC_REG_CTRL);
	v = readl(mdev->base + MACC_REG_CTRL);
	writel(v | BIT(0), mdev->base + MACC_REG_CTRL);
	msleep(10);

	dev_info(mdev->dev, "MACC init: 000=%08x 114=%08x 11c=%08x 1c=%08x\n",
		 readl(mdev->base + MACC_REG_MODE),
		 readl(mdev->base + MACC_REG_IRQ_EN),
		 readl(mdev->base + MACC_REG_STAT),
		 readl(mdev->base + MACC_REG_CTRL));
	return 0;
}

static irqreturn_t macc_isr(int irq, void *data)
{
	struct macc_dev *mdev = data;
	u32 status = readl(mdev->base + MACC_REG_STAT);

	if (!(status & MACC_IRQ_DONE))
		return IRQ_NONE;

	/* W1C status: writing 1 to bit 3 clears the done flag (ePOS ack). */
	writel((status & ~0xfu) | MACC_IRQ_DONE, mdev->base + MACC_REG_STAT);
	complete(&mdev->done);
	return IRQ_HANDLED;
}

static int macc_hw_run(struct macc_dev *mdev, dma_addr_t src, dma_addr_t dst,
		       u32 width, u32 height, u32 mode, u32 *status_out,
		       u64 *elapsed_ns)
{
	ktime_t t0;
	u32 status, v;
	unsigned long left;

	mutex_lock(&mdev->lock);

	/* Clear stale status, rearm completion, unmask the done IRQ. */
	v = readl(mdev->base + MACC_REG_STAT);
	writel((v & ~0xfu) | MACC_IRQ_DONE, mdev->base + MACC_REG_STAT);
	reinit_completion(&mdev->done);
	v = readl(mdev->base + MACC_REG_IRQ_EN);
	writel(v | MACC_IRQ_EN_DONE, mdev->base + MACC_REG_IRQ_EN);

	writel(lower_32_bits(src), mdev->base + MACC_REG_SRC_LO);
	writel(upper_32_bits(src), mdev->base + MACC_REG_SRC_HI);
	writel(lower_32_bits(dst), mdev->base + MACC_REG_DST_LO);
	writel(upper_32_bits(dst), mdev->base + MACC_REG_DST_HI);
	writel((width & 0xffff) | ((height & 0xffff) << 16),
	       mdev->base + MACC_REG_SIZE);
	/* fmt=3 -> bit 4 set, 32bpp XRGB8888 */
	writel((mode & 0xf) | BIT(4), mdev->base + MACC_REG_FMT);
	dma_wmb();

	t0 = ktime_get();
	writel(0x0cu | (3u << 27), mdev->base + MACC_REG_START);

	left = wait_for_completion_timeout(&mdev->done,
					   msecs_to_jiffies(MACC_TIMEOUT_MS));
	*elapsed_ns = ktime_to_ns(ktime_sub(ktime_get(), t0));
	status = readl(mdev->base + MACC_REG_STAT);
	*status_out = status;

	/* Mask the done IRQ and acknowledge any remaining pending flag. */
	v = readl(mdev->base + MACC_REG_IRQ_EN);
	writel(v & ~MACC_IRQ_EN_DONE, mdev->base + MACC_REG_IRQ_EN);
	if (status & MACC_IRQ_DONE)
		writel((status & ~0xfu) | MACC_IRQ_DONE, mdev->base + MACC_REG_STAT);
	mb();
	mutex_unlock(&mdev->lock);

	if (!left) {
		dev_err(mdev->dev,
			"MACC timeout: w=%u h=%u mode=%u status=%08x 1c=%08x 114=%08x\n",
			width, height, mode, status,
			readl(mdev->base + MACC_REG_CTRL),
			readl(mdev->base + MACC_REG_IRQ_EN));
		return -ETIMEDOUT;
	}
	if (status & BIT(18)) {
		dev_err(mdev->dev, "MACC error: status=%08x w=%u h=%u mode=%u\n",
			status, width, height, mode);
		return -EIO;
	}
	return 0;
}

int macc_kernel_rotate(dma_addr_t src_pa, dma_addr_t dst_pa,
		       u32 width, u32 height, u32 mode, u32 *status)
{
	struct macc_dev *mdev = macc_dev;
	u64 elapsed;

	if (!mdev)
		return -ENODEV;
	if (!src_pa || !dst_pa || !width || !height || mode > MACC_MODE_MAX)
		return -EINVAL;
	return macc_hw_run(mdev, src_pa, dst_pa, width, height, mode,
			   status, &elapsed);
}
EXPORT_SYMBOL_GPL(macc_kernel_rotate);

static long macc_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct macc_dev *mdev = macc_dev;
	struct macc_job job;
	struct macc_import src, dst;
	u32 out_w, out_h;
	size_t src_need, dst_need;
	int ret;

	if (!mdev)
		return -ENODEV;
	if (cmd != MACC_IOC_ROTATE)
		return -ENOTTY;
	if (copy_from_user(&job, (void __user *)arg, sizeof(job)))
		return -EFAULT;
	if (!job.src_width || !job.src_height ||
	    job.src_width > MACC_MAX_DIM || job.src_height > MACC_MAX_DIM)
		return -EINVAL;
	if (job.mode > MACC_MODE_MAX)
		return -EINVAL;

	if (job.mode == 1 || job.mode == 3) {
		out_w = job.src_height;
		out_h = job.src_width;
	} else {
		out_w = job.src_width;
		out_h = job.src_height;
	}
	src_need = (size_t)job.src_width * job.src_height * 4;
	dst_need = (size_t)out_w * out_h * 4;

	ret = macc_import_contig(mdev->dev, job.src_fd, DMA_TO_DEVICE, &src);
	if (ret) {
		dev_err(mdev->dev, "import src dma-buf fd %d failed: %d\n",
			job.src_fd, ret);
		return ret;
	}
	ret = macc_import_contig(mdev->dev, job.dst_fd, DMA_FROM_DEVICE, &dst);
	if (ret) {
		dev_err(mdev->dev, "import dst dma-buf fd %d failed: %d\n",
			job.dst_fd, ret);
		macc_release_import(&src);
		return ret;
	}
	if (src.size < src_need || dst.size < dst_need) {
		ret = -EINVAL;
		goto out;
	}

	job.status = 0;
	job.elapsed_ns = 0;
	ret = macc_hw_run(mdev, src.pa, dst.pa, job.src_width, job.src_height,
			  job.mode, &job.status, &job.elapsed_ns);
	if (copy_to_user((void __user *)arg, &job, sizeof(job)))
		ret = ret ? ret : -EFAULT;

out:
	macc_release_import(&dst);
	macc_release_import(&src);
	return ret;
}

static const struct file_operations macc_fops = {
	.owner		= THIS_MODULE,
	.unlocked_ioctl	= macc_ioctl,
	.llseek		= noop_llseek,
};

static struct miscdevice macc_misc = {
	.minor	= MISC_DYNAMIC_MINOR,
	.name	= "macc",
	.fops	= &macc_fops,
	.mode	= 0666,
};

static int macc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct macc_dev *mdev;
	int ret;

	if (macc_dev)
		return -EBUSY;

	mdev = devm_kzalloc(dev, sizeof(*mdev), GFP_KERNEL);
	if (!mdev)
		return -ENOMEM;
	mdev->dev = dev;
	mutex_init(&mdev->lock);
	init_completion(&mdev->done);

	mdev->irq = platform_get_irq(pdev, 0);
	if (mdev->irq < 0)
		return dev_err_probe(dev, mdev->irq, "missing IRQ\n");

	ret = dma_coerce_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	mdev->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(mdev->base))
		return PTR_ERR(mdev->base);
	mdev->ccm = devm_ioremap(dev, MACC_PHYS_CCM, MACC_CCM_SIZE);
	mdev->sramc = devm_ioremap(dev, MACC_PHYS_SRAMC, MACC_SRAMC_SIZE);
	if (!mdev->ccm || !mdev->sramc)
		return -ENOMEM;

	mdev->clk_bus = devm_clk_get(dev, "bus");
	if (IS_ERR(mdev->clk_bus))
		return dev_err_probe(dev, PTR_ERR(mdev->clk_bus), "missing bus clock\n");
	mdev->clk_mod = devm_clk_get(dev, "mod");
	if (IS_ERR(mdev->clk_mod))
		return dev_err_probe(dev, PTR_ERR(mdev->clk_mod), "missing mod clock\n");
	mdev->clk_ram = devm_clk_get(dev, "ram");
	if (IS_ERR(mdev->clk_ram))
		return dev_err_probe(dev, PTR_ERR(mdev->clk_ram), "missing ram clock\n");
	mdev->clk_pll = devm_clk_get(dev, "pll");
	if (IS_ERR(mdev->clk_pll))
		return dev_err_probe(dev, PTR_ERR(mdev->clk_pll), "missing pll clock\n");
	mdev->rst = devm_reset_control_get_exclusive(dev, "bus");
	if (IS_ERR(mdev->rst))
		return dev_err_probe(dev, PTR_ERR(mdev->rst), "missing reset\n");

	ret = clk_prepare_enable(mdev->clk_bus);
	if (ret)
		return ret;
	ret = clk_prepare_enable(mdev->clk_ram);
	if (ret)
		goto err_bus;
	ret = clk_prepare_enable(mdev->clk_mod);
	if (ret)
		goto err_ram;
	ret = clk_prepare_enable(mdev->clk_pll);
	if (ret)
		goto err_mod;

	ret = devm_request_irq(dev, mdev->irq, macc_isr, 0, "suniv-macc", mdev);
	if (ret) {
		dev_err(dev, "request_irq %d failed: %d\n", mdev->irq, ret);
		goto err_pll;
	}

	ret = macc_hw_init(mdev);
	if (ret)
		goto err_pll;

	ret = misc_register(&macc_misc);
	if (ret)
		goto err_pll;

	macc_dev = mdev;
	platform_set_drvdata(pdev, mdev);
	dev_info(dev, "suniv MACC registered as /dev/macc (irq %d)\n", mdev->irq);
	return 0;

err_pll:
	clk_disable_unprepare(mdev->clk_pll);
err_mod:
	clk_disable_unprepare(mdev->clk_mod);
err_ram:
	clk_disable_unprepare(mdev->clk_ram);
err_bus:
	clk_disable_unprepare(mdev->clk_bus);
	return ret;
}

static void macc_remove(struct platform_device *pdev)
{
	struct macc_dev *mdev = platform_get_drvdata(pdev);

	misc_deregister(&macc_misc);
	macc_dev = NULL;
	clk_disable_unprepare(mdev->clk_pll);
	clk_disable_unprepare(mdev->clk_mod);
	clk_disable_unprepare(mdev->clk_ram);
	clk_disable_unprepare(mdev->clk_bus);
}

static const struct of_device_id macc_of_match[] = {
	{ .compatible = "allwinner,suniv-f1c100s-macc" },
	{ }
};
MODULE_DEVICE_TABLE(of, macc_of_match);

static struct platform_driver macc_driver = {
	.probe	= macc_probe,
	.remove	= macc_remove,
	.driver	= {
		.name		= "suniv-macc",
		.of_match_table	= macc_of_match,
	},
};

module_platform_driver(macc_driver);

MODULE_DESCRIPTION("Allwinner suniv MACC 2D rotation driver");
MODULE_LICENSE("GPL");
