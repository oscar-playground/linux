// SPDX-License-Identifier: GPL-2.0
/*
 * camss-vfe-530.c
 *
 * Qualcomm MSM Camera Subsystem - TFE (Thin Front End) Module v530
 * (SM6375 / holi)
 *
 * The vendor TFE register offsets are relative to the TFE base at
 * 0x5c6e000.  Our DT maps "vfe0" at 0x5c6f000 (vendor base + 0x1000), so
 * the offsets below are the vendor ones minus 0x1000: top at 0x0000, RDI
 * at 0x0460, bus at 0x0a00 and the RDI RAM clients at 0x1300.
 */

#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>

#include "camss.h"
#include "camss-vfe.h"

#define TFE_TOP_HW_VERSION		0x0000
#define TFE_TOP_GLOBAL_RESET		0x0014
#define	    TFE_GLOBAL_RESET_HW_AND_REG	BIT(0)
#define TFE_TOP_IRQ_CMD			0x0030
#define	    TFE_IRQ_CMD_GLOBAL_CLEAR	BIT(0)
#define TFE_TOP_IRQ_MASK(n)		(0x0034 + (n) * 4)
#define TFE_TOP_IRQ_CLEAR(n)		(0x0040 + (n) * 4)
#define TFE_TOP_IRQ_STATUS(n)		(0x004c + (n) * 4)
#define TFE_TOP_REG_UPDATE		0x002c

#define TFE_RDI_MODULE_CFG(n)		(0x0460 + (n) * 0x200)
#define	    TFE_RDI_OUT_EN		BIT(0)
#define TFE_RDI_EPOCH_IRQ(n)		(0x0470 + (n) * 0x200)
#define TFE_RDI_EPOCH_CFG		0x00140014
#define TFE_IRQ_BUS_TOP			BIT(1)

#define TFE_BUS_CGC_OVERRIDE		0x0a08
#define	    TFE_BUS_CGC_OVERRIDE_ALL	GENMASK(26, 0)
#define TFE_BUS_IRQ_MASK(n)		(0x0a18 + (n) * 4)
#define TFE_BUS_IRQ_CLEAR(n)		(0x0a20 + (n) * 4)
#define TFE_BUS_IRQ_STATUS(n)		(0x0a28 + (n) * 4)
#define TFE_BUS_IRQ_CMD			0x0a30
#define TFE_BUS_RUP_DONE		BIT(1)
#define TFE_BUS_COMP_DONE(n)		BIT(13 + (n))
#define TFE_BUS_OVERFLOW_CLEAR		0x0a60
#define TFE_BUS_CCIF_STATUS		0x0a64
#define TFE_BUS_OVERFLOW_STATUS		0x0a68
#define TFE_BUS_IMGSZ_STATUS		0x0a70
#define TFE_BUS_ERR_CONS_VIOLATION	BIT(28)
#define TFE_BUS_ERR_VIOLATION		BIT(30)
#define TFE_BUS_ERR_IMAGE_SIZE		BIT(31)
#define TFE_BUS_ERR_MASK		(TFE_BUS_ERR_CONS_VIOLATION | \
					 TFE_BUS_ERR_VIOLATION | \
					 TFE_BUS_ERR_IMAGE_SIZE)

/* RDI0..2 are bus write clients 7..9 */
#define TFE_RDI_WM(n)			(0x1300 + (n) * 0x100)
#define	    TFE_WM_CFG_EN		BIT(0)
#define	    TFE_WM_CFG_MODE		BIT(16)
#define TFE_WM_IMAGE_ADDR(n)		(TFE_RDI_WM(n) + 0x04)
#define TFE_WM_FRAME_INCR(n)		(TFE_RDI_WM(n) + 0x08)
#define TFE_WM_IMAGE_CFG_0(n)		(TFE_RDI_WM(n) + 0x0c)
#define TFE_WM_IMAGE_CFG_1(n)		(TFE_RDI_WM(n) + 0x10)
#define TFE_WM_IMAGE_CFG_2(n)		(TFE_RDI_WM(n) + 0x14)
#define TFE_WM_PACKER_CFG(n)		(TFE_RDI_WM(n) + 0x18)
#define	    TFE_WM_PACKER_FMT_MIPI_RAW	0xa
#define TFE_WM_BW_LIMIT(n)		(TFE_RDI_WM(n) + 0x1c)
#define TFE_WM_IRQ_SUBSAMPLE_PERIOD(n)	(TFE_RDI_WM(n) + 0x30)
#define TFE_WM_IRQ_SUBSAMPLE_PATTERN(n)	(TFE_RDI_WM(n) + 0x34)
#define TFE_WM_FRAMEDROP_PERIOD(n)	(TFE_RDI_WM(n) + 0x38)
#define TFE_WM_FRAMEDROP_PATTERN(n)	(TFE_RDI_WM(n) + 0x3c)

static u32 vfe_hw_version_530(struct vfe_device *vfe)
{
	return readl_relaxed(vfe->base + TFE_TOP_HW_VERSION);
}

static void vfe_global_reset_530(struct vfe_device *vfe)
{
	writel_relaxed(TFE_GLOBAL_RESET_HW_AND_REG,
		       vfe->base + TFE_TOP_GLOBAL_RESET);
	complete(&vfe->reset_complete);
}

static void vfe_enable_irq_530(struct vfe_device *vfe, u8 rdi)
{
	u32 val;

	val = readl_relaxed(vfe->base + TFE_TOP_IRQ_MASK(0));
	val |= TFE_IRQ_BUS_TOP;
	writel_relaxed(val, vfe->base + TFE_TOP_IRQ_MASK(0));

	val = readl_relaxed(vfe->base + TFE_BUS_IRQ_MASK(0));
	val |= TFE_BUS_COMP_DONE(rdi) | TFE_BUS_RUP_DONE | TFE_BUS_ERR_MASK;
	writel_relaxed(val, vfe->base + TFE_BUS_IRQ_MASK(0));

	/*
	 * The bus error/overflow status registers are sticky.  Clear them
	 * before the first frame so that anything seen later is a real event,
	 * not something left over from probe/reset.
	 */
	writel_relaxed(~0U, vfe->base + TFE_BUS_IRQ_CLEAR(0));
	writel_relaxed(~0U, vfe->base + TFE_BUS_IRQ_CLEAR(1));
	writel_relaxed(~0U, vfe->base + TFE_BUS_OVERFLOW_CLEAR);
	writel_relaxed(~0U, vfe->base + TFE_BUS_CCIF_STATUS);
	writel_relaxed(~0U, vfe->base + TFE_BUS_OVERFLOW_STATUS);
	writel_relaxed(~0U, vfe->base + TFE_BUS_IMGSZ_STATUS);

	/* IRQ_CLEAR only stages the clear; IRQ_CMD applies it. */
	writel_relaxed(1, vfe->base + TFE_BUS_IRQ_CMD);
	writel_relaxed(TFE_IRQ_CMD_GLOBAL_CLEAR, vfe->base + TFE_TOP_IRQ_CMD);
}

static void vfe_wm_start_530(struct vfe_device *vfe, u8 rdi,
			     struct vfe_line *line)
{
	struct v4l2_pix_format_mplane *pix =
		&line->video_out.active_fmt.fmt.pix_mp;

	writel_relaxed(TFE_BUS_CGC_OVERRIDE_ALL,
		       vfe->base + TFE_BUS_CGC_OVERRIDE);

	/*
	 * Frame-based RDI: the vendor cam_tfe_bus_acquire_rdi_wm() leaves
	 * width = 0xffff / height = 0 for the non-line-based MIPI RAW case;
	 * the frame is bounded by frame_incr and the line stride is carried
	 * by image_cfg_2.
	 */
	writel_relaxed(0xf, vfe->base + TFE_WM_BW_LIMIT(rdi));
	writel_relaxed(0xffff, vfe->base + TFE_WM_IMAGE_CFG_0(rdi));
	writel_relaxed(TFE_WM_PACKER_FMT_MIPI_RAW,
		       vfe->base + TFE_WM_PACKER_CFG(rdi));

	/* one IRQ per frame, no dropped frames */
	writel_relaxed(1, vfe->base + TFE_WM_IRQ_SUBSAMPLE_PATTERN(rdi));
	writel_relaxed(0, vfe->base + TFE_WM_IRQ_SUBSAMPLE_PERIOD(rdi));
	writel_relaxed(1, vfe->base + TFE_WM_FRAMEDROP_PATTERN(rdi));
	writel_relaxed(0, vfe->base + TFE_WM_FRAMEDROP_PERIOD(rdi));

	/* RDI output enable and epoch config */
	writel_relaxed(TFE_RDI_OUT_EN, vfe->base + TFE_RDI_MODULE_CFG(rdi));
	writel_relaxed(TFE_RDI_EPOCH_CFG, vfe->base + TFE_RDI_EPOCH_IRQ(rdi));

	/*
	 * Keep the write master disabled until vfe_wm_update() has programmed
	 * a real buffer address; enabling it here would start it on a stale
	 * address and latch a violation before the first reg_update.
	 */
	writel_relaxed(0, vfe->base + TFE_RDI_WM(rdi));

	vfe_enable_irq_530(vfe, rdi);

	dev_dbg(vfe->camss->dev, "RDI%u width %u height %u stride %u\n", rdi,
		pix->width, pix->height, pix->plane_fmt[0].bytesperline);
}

static void vfe_wm_stop_530(struct vfe_device *vfe, u8 rdi)
{
	writel_relaxed(0, vfe->base + TFE_RDI_MODULE_CFG(rdi));
	writel_relaxed(0, vfe->base + TFE_RDI_WM(rdi));
}

static void vfe_wm_update_530(struct vfe_device *vfe, u8 rdi, u32 addr,
			      struct vfe_line *line)
{
	struct v4l2_pix_format_mplane *pix =
		&line->video_out.active_fmt.fmt.pix_mp;
	u32 stride = pix->plane_fmt[0].bytesperline;

	/* Mirror cam_tfe_bus_update_wm(): the whole WM register set. */
	writel_relaxed(0xffff, vfe->base + TFE_WM_IMAGE_CFG_0(rdi));
	writel_relaxed(0, vfe->base + TFE_WM_IMAGE_CFG_1(rdi));
	writel_relaxed(stride, vfe->base + TFE_WM_IMAGE_CFG_2(rdi));
	writel_relaxed(stride * pix->height,
		       vfe->base + TFE_WM_FRAME_INCR(rdi));
	writel_relaxed(addr, vfe->base + TFE_WM_IMAGE_ADDR(rdi));
	writel_relaxed(TFE_WM_CFG_EN | TFE_WM_CFG_MODE,
		       vfe->base + TFE_RDI_WM(rdi));
}

static void vfe_reg_update_530(struct vfe_device *vfe,
			       enum vfe_line_id line_id)
{
	/* CAMIF update is bit 0, RDI0..2 are bits 1..3 */
	writel_relaxed(BIT(line_id + 1), vfe->base + TFE_TOP_REG_UPDATE);
}

static void vfe_reg_update_clear_530(struct vfe_device *vfe,
				     enum vfe_line_id line_id)
{
}

static irqreturn_t vfe_isr_530(int irq, void *dev)
{
	struct vfe_device *vfe = dev;
	u32 top0, top1, top2, bus0, bus1;
	int i;

	top0 = readl_relaxed(vfe->base + TFE_TOP_IRQ_STATUS(0));
	top1 = readl_relaxed(vfe->base + TFE_TOP_IRQ_STATUS(1));
	top2 = readl_relaxed(vfe->base + TFE_TOP_IRQ_STATUS(2));
	bus0 = readl_relaxed(vfe->base + TFE_BUS_IRQ_STATUS(0));
	bus1 = readl_relaxed(vfe->base + TFE_BUS_IRQ_STATUS(1));

	/*
	 * Always consume the bus status, not only when top0 has the bus-write
	 * bit set: the comp-done bit can arrive between the top-status read
	 * and the clear, and the IRQ is edge-triggered.
	 */
	for (i = 0; i < 3; i++)
		if (bus0 & TFE_BUS_COMP_DONE(i))
			vfe_buf_done(vfe, i);

	if (top0)
		writel_relaxed(top0, vfe->base + TFE_TOP_IRQ_CLEAR(0));
	if (top1)
		writel_relaxed(top1, vfe->base + TFE_TOP_IRQ_CLEAR(1));
	if (top2)
		writel_relaxed(top2, vfe->base + TFE_TOP_IRQ_CLEAR(2));
	if (bus0)
		writel_relaxed(bus0, vfe->base + TFE_BUS_IRQ_CLEAR(0));
	if (bus1)
		writel_relaxed(bus1, vfe->base + TFE_BUS_IRQ_CLEAR(1));

	/*
	 * IRQ_CLEAR only stages the clear; IRQ_CMD applies it.  Only the bits
	 * read above are cleared, so a comp-done arriving in between
	 * re-raises the line and triggers a new edge.
	 */
	writel_relaxed(1, vfe->base + TFE_BUS_IRQ_CMD);
	writel_relaxed(TFE_IRQ_CMD_GLOBAL_CLEAR, vfe->base + TFE_TOP_IRQ_CMD);

	return IRQ_HANDLED;
}

static int vfe_halt_530(struct vfe_device *vfe)
{
	/* rely on vfe_disable_output() to stop the TFE */
	return 0;
}

static const struct camss_video_ops vfe_video_ops_530 = {
	.queue_buffer = vfe_queue_buffer_v2,
	.flush_buffers = vfe_flush_buffers,
};

static void vfe_subdev_init_530(struct device *dev, struct vfe_device *vfe)
{
	vfe->video_ops = vfe_video_ops_530;
}

const struct vfe_hw_ops vfe_ops_530 = {
	.global_reset = vfe_global_reset_530,
	.hw_version = vfe_hw_version_530,
	.isr = vfe_isr_530,
	.pm_domain_off = vfe_pm_domain_off,
	.pm_domain_on = vfe_pm_domain_on,
	.subdev_init = vfe_subdev_init_530,
	.vfe_disable = vfe_disable,
	.vfe_enable = vfe_enable_v2,
	.vfe_halt = vfe_halt_530,
	.vfe_wm_start = vfe_wm_start_530,
	.vfe_wm_stop = vfe_wm_stop_530,
	.vfe_wm_update = vfe_wm_update_530,
	.reg_update = vfe_reg_update_530,
	.reg_update_clear = vfe_reg_update_clear_530,
};
