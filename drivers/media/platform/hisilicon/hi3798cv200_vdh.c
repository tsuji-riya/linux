// SPDX-License-Identifier: GPL-2.0
/*
 * HiSilicon Hi3798CV200 video decoder (VDH), H.264
 *
 * The VDH decodes one picture per start: the CPU writes a picture message and
 * a linked list of slice messages, and it decodes them into a tiled frame,
 * which the CPU then converts to linear NV12.
 *
 * shortcut: H.264 progressive 8-bit 4:2:0 only, add the interlaced fields and
 * the other codecs' messages when something needs them.
 */

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/reset.h>
#include <linux/workqueue.h>
#include <media/media-device.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-event.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-mem2mem.h>
#include <media/videobuf2-dma-contig.h>

#include "hi3798cv200_vdh_cabac.h"

#define VDH_NAME		"hi3798cv200-vdh"

#define VDH_START		0x0000
#define VDH_CFG0		0x0008
#define  CFG0_DECODE		0x41000000
#define VDH_CFG1		0x000c
#define  CFG1_H264		0x0001d000	/* NV21, uncompressed */
#define VDH_PIC_MSG		0x0010
#define VDH_UP_MSG		0x0014
#define VDH_STREAM		0x0018
#define VDH_INT_STATE		0x001c
#define  INT_DONE		BIT(17)
#define  INT_NUM_SEGMENTS	GENMASK(16, 0)
#define VDH_INT_CLEAR		0x0020
#define VDH_INT_MASK		0x0024
#define VDH_BUS_CFG(n)		(0x003c + 4 * (n))	/* 7 of them */
#define VDH_YADDR		0x0060
#define VDH_YSTRIDE		0x0064
#define VDH_UVOFFSET		0x0068
#define VDH_HEAD_OFFSET		0x006c
#define VDH_PPFD_ADDR		0x0080
#define VDH_PPFD_LEN		0x0084
#define VDH_REF_TYPE		0x0094
#define VDH_FRAME_ONLY		0x0098
#define VDH_9C			0x009c
#define SCD_CODEC		0xc000
#define SCD_CFG			0xc004
#define SCD_8			0xc008
#define SCD_C			0xc00c
#define SMMU_CTRL		0xf000
#define  SMMU_BYPASS		BIT(0)
#define SMMU_INT_MASK		0xf020

/* Per context: what the CPU tells the VDH about the picture, in one buffer. */
#define SLOT_SIZE		0x500
#define UP_MSG_SIZE		(4 * SLOT_SIZE)	/* written by the VDH */
#define PIC_MSG_OFFSET		UP_MSG_SIZE
#define SLICE_MSG_OFFSET(n)	(UP_MSG_SIZE + ((n) + 1) * SLOT_SIZE)
#define MAX_SLICES		200
#define MSG_SIZE		SLICE_MSG_OFFSET(MAX_SLICES)
#define MAX_SEGMENTS		200

/* Per device: line buffers. The gaps between them are the vendor driver's. */
#define SCRATCH_D5		0x00b000
#define SCRATCH_D6		0x10b000
#define SCRATCH_D8		0x20b000
#define SCRATCH_D59		0x30b000
#define SCRATCH_CABAC		0x40b000
#define SCRATCH_SIZE		(SCRATCH_CABAC + sizeof(vdh_cabac_table))

#define VDH_MIN_SIZE		64
#define VDH_MAX_WIDTH		4096
#define VDH_MAX_HEIGHT		2304
#define VDH_TIMEOUT_MS		500

struct vdh_dev {
	struct device *dev;
	void __iomem *base;
	struct clk *clk;
	struct reset_control *rst;
	struct v4l2_device v4l2_dev;
	struct video_device vfd;
	struct media_device mdev;
	struct v4l2_m2m_dev *m2m_dev;
	struct mutex lock;		/* ioctls and queues */
	struct delayed_work watchdog;
	u32 int_state;
	void *scratch;
	dma_addr_t scratch_dma;
};

struct vdh_buffer {
	struct v4l2_m2m_buffer base;
	void *tiled;
	dma_addr_t tiled_dma;
	size_t tiled_size;
	void *mv;
	dma_addr_t mv_dma;
	size_t mv_size;
};

enum { CTRL_SPS, CTRL_PPS, CTRL_SCALING, CTRL_SLICE, CTRL_WEIGHTS, CTRL_DECODE,
	CTRL_MODE, CTRL_START_CODE, CTRL_PROFILE, NUM_CTRLS };

struct vdh_ctx {
	struct v4l2_fh fh;
	struct vdh_dev *vdh;
	struct v4l2_ctrl_handler hdl;
	struct v4l2_ctrl *ctrls[NUM_CTRLS];
	struct v4l2_pix_format src_fmt;
	struct v4l2_pix_format dst_fmt;

	void *msg;
	dma_addr_t msg_dma;
	u8 *stream;
	dma_addr_t stream_dma;
	size_t stream_size;

	/* The picture being collected */
	unsigned int num_slices;
	u32 last_first_mb;
	size_t stream_used;
	bool error;
	/*
	 * The motion vector buffers name references by slot, so a reference
	 * keeps its slot for as long as it is one.
	 */
	struct vdh_buffer *slots[V4L2_H264_NUM_DPB_ENTRIES];
	u8 dpb_slot[V4L2_H264_NUM_DPB_ENTRIES];
};

static inline struct vdh_ctx *file_to_ctx(struct file *file)
{
	return container_of(file_to_v4l2_fh(file), struct vdh_ctx, fh);
}

static inline struct vdh_buffer *to_vdh_buffer(struct vb2_buffer *vb)
{
	return container_of(to_vb2_v4l2_buffer(vb), struct vdh_buffer, base.vb);
}

/* Tiles are 256 bytes wide; frames start on a tile and end on 32 lines. */
static u32 vdh_tiled_stride(struct vdh_ctx *ctx)
{
	return ALIGN(ctx->dst_fmt.width, 256);
}

static u32 vdh_tiled_luma_size(struct vdh_ctx *ctx)
{
	return vdh_tiled_stride(ctx) * ALIGN(ctx->dst_fmt.height, 32);
}

static void vdh_reset(struct vdh_dev *vdh)
{
	reset_control_assert(vdh->rst);
	usleep_range(100, 200);
	reset_control_deassert(vdh->rst);
	usleep_range(100, 200);
}

/*
 * A luma tile has 16 lines and a chroma tile 8. A tile is stored as four
 * columns of 64 bytes, and a column as groups of four lines that are two lines
 * apart. These are the first lines of the groups; every other row of tiles
 * has the odd and even lines the other way round.
 */
static const u8 vdh_luma_order[4][4] = {
	{ 0, 8, 1, 9 }, { 1, 9, 8, 0 }, { 8, 0, 9, 1 }, { 9, 1, 0, 8 },
};

static const u8 vdh_chroma_order[4][2] = {
	{ 0, 1 }, { 1, 0 }, { 1, 0 }, { 0, 1 },
};

static void vdh_copy_line(u8 *dst, const u8 *src, bool swap)
{
	const u64 mask = 0x00ff00ff00ff00ffULL;
	const u64 *s = (const u64 *)src;
	u64 *d = (u64 *)dst;
	int i;

	if (!swap) {
		memcpy(dst, src, 64);
		return;
	}
	for (i = 0; i < 8; i++)
		d[i] = (s[i] & mask) << 8 | (s[i] >> 8 & mask);
}

static void vdh_detile(u8 *dst, u32 dst_stride, const u8 *src, u32 width,
		       u32 height, u32 tile_height, const u8 *order, bool swap)
{
	u32 groups = tile_height / 4;
	u32 x, y, g, i, line;

	for (y = 0; y < height; y += tile_height) {
		for (x = 0; x < ALIGN(width, 256); x += 64) {
			const u8 *first = order + (x / 64 % 4) * groups;

			for (g = 0; g < groups; g++) {
				for (i = 0; i < 4; i++, src += 64) {
					line = y + (first[g] ^ (y / tile_height & 1)) + 2 * i;
					if (x < width && line < height)
						vdh_copy_line(dst + line * dst_stride + x,
							      src, swap);
				}
			}
		}
	}
}

static void vdh_convert(struct vdh_ctx *ctx, struct vdh_buffer *buf)
{
	const struct v4l2_pix_format *fmt = &ctx->dst_fmt;
	u8 *dst = vb2_plane_vaddr(&buf->base.vb.vb2_buf, 0);

	dma_sync_single_for_cpu(ctx->vdh->dev, buf->tiled_dma, buf->tiled_size,
				DMA_FROM_DEVICE);
	vdh_detile(dst, fmt->bytesperline, buf->tiled, fmt->width, fmt->height,
		   16, vdh_luma_order[0], false);
	/* The VDH can swap U and V itself, but then repeats some samples. */
	vdh_detile(dst + fmt->bytesperline * fmt->height, fmt->bytesperline,
		   buf->tiled + vdh_tiled_luma_size(ctx), fmt->width,
		   fmt->height / 2, 8, vdh_chroma_order[0], true);
	/* Written by the CPU, for the display and the GPU */
	dma_sync_single_for_device(ctx->vdh->dev,
				   vb2_dma_contig_plane_dma_addr(&buf->base.vb.vb2_buf, 0),
				   fmt->sizeimage, DMA_TO_DEVICE);
}

static struct vdh_buffer *vdh_find_ref(struct vdh_ctx *ctx, u64 ts)
{
	struct vb2_queue *vq = v4l2_m2m_get_dst_vq(ctx->fh.m2m_ctx);
	struct vb2_buffer *vb = vb2_find_buffer(vq, ts);

	return vb ? to_vdh_buffer(vb) : NULL;
}

static void vdh_assign_slots(struct vdh_ctx *ctx,
			     const struct v4l2_ctrl_h264_decode_params *dec)
{
	struct vdh_buffer *refs[V4L2_H264_NUM_DPB_ENTRIES] = {};
	unsigned long used = 0;
	int i, slot;

	for (i = 0; i < ARRAY_SIZE(refs); i++) {
		ctx->dpb_slot[i] = 0;
		if (!(dec->dpb[i].flags & V4L2_H264_DPB_ENTRY_FLAG_ACTIVE))
			continue;
		refs[i] = vdh_find_ref(ctx, dec->dpb[i].reference_ts);
		for (slot = 0; refs[i] && slot < ARRAY_SIZE(refs); slot++) {
			if (ctx->slots[slot] != refs[i])
				continue;
			ctx->dpb_slot[i] = slot;
			used |= BIT(slot);
			refs[i] = NULL;
		}
	}
	for (slot = 0; slot < ARRAY_SIZE(refs); slot++)
		if (!(used & BIT(slot)))
			ctx->slots[slot] = NULL;
	for (i = 0; i < ARRAY_SIZE(refs); i++) {
		if (!refs[i])
			continue;
		slot = find_first_zero_bit(&used, ARRAY_SIZE(refs));
		ctx->slots[slot] = refs[i];
		ctx->dpb_slot[i] = slot;
		used |= BIT(slot);
	}
}

static void vdh_write_scaling(__le32 *msg, const u8 *list, unsigned int size,
			      unsigned int width)
{
	u8 *out = (u8 *)msg;
	unsigned int i, x;

	/* In each row, the even columns go before the odd ones. */
	for (i = 0; i < size; i += width)
		for (x = 0; x < width; x++)
			out[i + (x & 1) * width / 2 + x / 2] = list[i + x];
}

static void vdh_write_picture(struct vdh_ctx *ctx, struct vdh_buffer *dst)
{
	const struct v4l2_ctrl_h264_pps *pps = ctx->ctrls[CTRL_PPS]->p_cur.p;
	const struct v4l2_ctrl_h264_decode_params *dec =
		ctx->ctrls[CTRL_DECODE]->p_cur.p;
	const struct v4l2_ctrl_h264_scaling_matrix *scaling =
		ctx->ctrls[CTRL_SCALING]->p_cur.p;
	dma_addr_t scratch = ctx->vdh->scratch_dma;
	struct vdh_buffer *fallback = dst;
	__le32 msg[120] = {};
	int i;

	vdh_assign_slots(ctx, dec);
	for (i = 0; i < ARRAY_SIZE(ctx->slots); i++) {
		if (ctx->slots[i]) {
			fallback = ctx->slots[i];
			break;
		}
	}

	msg[0] = cpu_to_le32(((ctx->dst_fmt.width / 16) - 1) |
			     ((ctx->dst_fmt.height / 16) - 1) << 16 |
			     BIT(25) /* 4:2:0 */ |
			     (pps->flags & V4L2_H264_PPS_FLAG_CONSTRAINED_INTRA_PRED ?
			      BIT(26) : 0) |
			     (pps->flags & V4L2_H264_PPS_FLAG_ENTROPY_CODING_MODE ?
			      BIT(27) : 0) |
			     (pps->flags & V4L2_H264_PPS_FLAG_TRANSFORM_8X8_MODE ?
			      BIT(28) : 0) |
			     (dec->nal_ref_idc ? BIT(31) : 0));
	msg[1] = cpu_to_le32(dst->tiled_dma);
	msg[2] = cpu_to_le32(min(dec->top_field_order_cnt,
				 dec->bottom_field_order_cnt));
	msg[5] = cpu_to_le32(scratch + SCRATCH_D5);
	msg[6] = cpu_to_le32(scratch + SCRATCH_D6);
	msg[7] = cpu_to_le32(dst->mv_dma);
	msg[8] = cpu_to_le32(scratch + SCRATCH_D8);
	msg[9] = cpu_to_le32(ctx->msg_dma + SLICE_MSG_OFFSET(0));
	for (i = 0; i < ARRAY_SIZE(ctx->slots); i++)
		msg[10 + i] = cpu_to_le32((ctx->slots[i] ?: fallback)->tiled_dma);
	msg[26] = cpu_to_le32(scratch + SCRATCH_CABAC);
	for (i = 0; i < ARRAY_SIZE(dec->dpb); i++) {
		if (!(dec->dpb[i].flags & V4L2_H264_DPB_ENTRY_FLAG_ACTIVE))
			continue;
		msg[27 + 2 * ctx->dpb_slot[i]] =
			cpu_to_le32(dec->dpb[i].top_field_order_cnt);
		msg[28 + 2 * ctx->dpb_slot[i]] =
			cpu_to_le32(dec->dpb[i].bottom_field_order_cnt);
	}
	msg[59] = cpu_to_le32(scratch + SCRATCH_D59);

	memset(&msg[64], 16, 224);
	if (pps->flags & V4L2_H264_PPS_FLAG_SCALING_MATRIX_PRESENT) {
		for (i = 0; i < 6; i++)
			vdh_write_scaling(&msg[64 + 4 * i],
					  scaling->scaling_list_4x4[i], 16, 4);
		for (i = 0; i < 2; i++)
			vdh_write_scaling(&msg[88 + 16 * i],
					  scaling->scaling_list_8x8[i], 64, 8);
	}
	memcpy(ctx->msg + PIC_MSG_OFFSET, msg, sizeof(msg));
}

/* Copy a NAL unit without its emulation prevention bytes. */
static size_t vdh_copy_nal(u8 *dst, const u8 *src, size_t len)
{
	unsigned int zeros = 0;
	size_t i, n = 0;

	for (i = 0; i < len; i++) {
		u8 byte = src[i];

		if (zeros >= 2 && byte == 3) {
			zeros = 0;
			continue;
		}
		zeros = byte ? 0 : zeros + 1;
		dst[n++] = byte;
	}
	return n;
}

static void vdh_write_refs(struct vdh_ctx *ctx, __le32 *msg, int list,
			   const struct v4l2_h264_reference *refs,
			   unsigned int num)
{
	const struct v4l2_ctrl_h264_decode_params *dec =
		ctx->ctrls[CTRL_DECODE]->p_cur.p;
	unsigned int i;

	for (i = 0; i < num; i++) {
		unsigned int index = refs[i].index % V4L2_H264_NUM_DPB_ENTRIES;

		if (dec->dpb[index].flags & V4L2_H264_DPB_ENTRY_FLAG_LONG_TERM)
			msg[12 + 4 * list + i / 8] |= cpu_to_le32(8U << i % 8 * 4);
		msg[20 + 8 * list + i / 4] |=
			cpu_to_le32((u32)ctx->dpb_slot[index] * 2 << i % 4 * 5);
	}
}

static void vdh_write_weights(struct vdh_ctx *ctx, __le32 *msg, int list,
			      unsigned int num)
{
	const struct v4l2_ctrl_h264_pred_weights *pw =
		ctx->ctrls[CTRL_WEIGHTS]->p_cur.p;
	const struct v4l2_h264_weight_factors *f = &pw->weight_factors[list];
	unsigned int i;

	for (i = 0; i < num; i++) {
		msg[64 + 32 * list + i] =
			cpu_to_le32((f->luma_offset[i] & 0xff) << 12 |
				    (f->luma_weight[i] & 0x1ff) << 3 |
				    pw->luma_log2_weight_denom);
		msg[128 + 32 * list + i] =
			cpu_to_le32((f->chroma_offset[i][0] & 0xff) << 12 |
				    (f->chroma_weight[i][0] & 0x1ff) << 3 |
				    pw->chroma_log2_weight_denom);
		msg[192 + 32 * list + i] =
			cpu_to_le32((f->chroma_offset[i][1] & 0xff) << 9 |
				    (f->chroma_weight[i][1] & 0x1ff));
	}
}

static int vdh_write_slice(struct vdh_ctx *ctx, struct vb2_v4l2_buffer *src)
{
	const struct v4l2_ctrl_h264_slice_params *sl =
		ctx->ctrls[CTRL_SLICE]->p_cur.p;
	const struct v4l2_ctrl_h264_pps *pps = ctx->ctrls[CTRL_PPS]->p_cur.p;
	const struct v4l2_ctrl_h264_sps *sps = ctx->ctrls[CTRL_SPS]->p_cur.p;
	const struct v4l2_ctrl_h264_decode_params *dec =
		ctx->ctrls[CTRL_DECODE]->p_cur.p;
	unsigned int num_l0 = 0, num_l1 = 0, type = 0, weighted = 0, n, i;
	size_t len = vb2_get_plane_payload(&src->vb2_buf, 0);
	u8 *nal = ctx->stream + ctx->stream_used;
	__le32 *out, msg[256] = {};
	u32 mbs = ctx->dst_fmt.width / 16 * ctx->dst_fmt.height / 16;
	u32 start, end;

	/* The VDH is given where each slice ends, so they must be in order. */
	if (sl->first_mb_in_slice >= mbs ||
	    (ctx->num_slices && sl->first_mb_in_slice <= ctx->last_first_mb))
		return -EINVAL;
	if (ctx->num_slices == MAX_SLICES || !len ||
	    ctx->stream_used + len > ctx->stream_size)
		return -ENOSPC;

	len = vdh_copy_nal(nal, vb2_plane_vaddr(&src->vb2_buf, 0), len);
	while (len && !nal[len - 1])
		len--;
	if (!len)
		return -EINVAL;
	end = len * 8 - __ffs(nal[len - 1]);
	start = sl->header_bit_size;
	if (pps->flags & V4L2_H264_PPS_FLAG_ENTROPY_CODING_MODE)
		start = ALIGN(start, 8);
	if (start >= end)
		return -EINVAL;

	switch (sl->slice_type) {
	case V4L2_H264_SLICE_TYPE_I:
		break;
	case V4L2_H264_SLICE_TYPE_P:
		type = 1;
		num_l0 = sl->num_ref_idx_l0_active_minus1 + 1;
		weighted = !!(pps->flags & V4L2_H264_PPS_FLAG_WEIGHTED_PRED);
		break;
	case V4L2_H264_SLICE_TYPE_B:
		type = 2;
		num_l0 = sl->num_ref_idx_l0_active_minus1 + 1;
		num_l1 = sl->num_ref_idx_l1_active_minus1 + 1;
		weighted = pps->weighted_bipred_idc;
		break;
	default:
		return -EINVAL;
	}
	/* 32 needs fields */
	if (num_l0 > 16 || num_l1 > 16)
		return -EINVAL;

	msg[0] = cpu_to_le32(ctx->stream_used + round_down(start / 8, 16));
	msg[1] = cpu_to_le32(start % 128);
	msg[2] = cpu_to_le32(end - start);
	msg[6] = cpu_to_le32((sl->first_mb_in_slice & 0xfffff) |
			     (sl->cabac_init_idc & 3) << 24 |
			     (u32)(26 + pps->pic_init_qp_minus26 +
				   sl->slice_qp_delta) << 26);
	msg[7] = cpu_to_le32(type | num_l0 << 2 | num_l1 << 8 |
			     (sps->flags & V4L2_H264_SPS_FLAG_DIRECT_8X8_INFERENCE ?
			      BIT(14) : 0) |
			     (type == 2 && sl->flags &
			      V4L2_H264_SLICE_FLAG_DIRECT_SPATIAL_MV_PRED ?
			      BIT(15) : 0) |
			     (num_l0 ? num_l0 - 1 : 0) << 16 |
			     (num_l1 ? num_l1 - 1 : 0) << 21);
	msg[10] = cpu_to_le32((pps->second_chroma_qp_index_offset & 31) |
			      (pps->chroma_qp_index_offset & 31) << 5 |
			      weighted << 16);
	msg[11] = cpu_to_le32(sl->disable_deblocking_filter_idc |
			      (sl->slice_beta_offset_div2 & 15) << 8 |
			      (sl->slice_alpha_c0_offset_div2 & 15) << 16);
	vdh_write_refs(ctx, msg, 0, sl->ref_pic_list0, num_l0);
	vdh_write_refs(ctx, msg, 1, sl->ref_pic_list1, num_l1);

	if (type == 2) {
		unsigned int col = sl->ref_pic_list1[0].index %
				   V4L2_H264_NUM_DPB_ENTRIES;
		struct vdh_buffer *buf = ctx->slots[ctx->dpb_slot[col]];

		if (!(dec->dpb[col].flags & V4L2_H264_DPB_ENTRY_FLAG_ACTIVE) || !buf)
			return -EINVAL;
		msg[8] = cpu_to_le32(buf->mv_dma);
	}

	/* For each slot, its lowest index in list 0, for temporal direct */
	for (i = num_l0; i--; ) {
		n = 2 * ctx->dpb_slot[sl->ref_pic_list0[i].index %
				      V4L2_H264_NUM_DPB_ENTRIES];
		msg[36 + n / 4] &= cpu_to_le32(~(0x3ffU << n % 4 * 5));
		msg[36 + n / 4] |= cpu_to_le32((i | i << 5) << n % 4 * 5);
	}

	if (weighted == 1) {
		vdh_write_weights(ctx, msg, 0, num_l0);
		vdh_write_weights(ctx, msg, 1, num_l1);
	}

	out = ctx->msg + SLICE_MSG_OFFSET(ctx->num_slices);
	msg[44] = cpu_to_le32(mbs - 1);
	memcpy(out, msg, sizeof(msg));
	if (ctx->num_slices) {
		__le32 *prev = ctx->msg + SLICE_MSG_OFFSET(ctx->num_slices - 1);

		prev[44] = cpu_to_le32(sl->first_mb_in_slice - 1);
		prev[63] = cpu_to_le32(ctx->msg_dma +
				       SLICE_MSG_OFFSET(ctx->num_slices));
	}
	ctx->last_first_mb = sl->first_mb_in_slice;
	ctx->num_slices++;
	ctx->stream_used += ALIGN(len, 16);
	return 0;
}

static void vdh_start(struct vdh_ctx *ctx, struct vdh_buffer *dst)
{
	struct vdh_dev *vdh = ctx->vdh;
	void __iomem *base = vdh->base;
	u32 mb_height = ctx->dst_fmt.height / 16;
	int i;

	dma_sync_single_for_device(vdh->dev, dst->tiled_dma, dst->tiled_size,
				   DMA_FROM_DEVICE);

	writel(readl(base + SMMU_CTRL) | SMMU_BYPASS, base + SMMU_CTRL);
	writel(0, base + SMMU_INT_MASK);
	writel(0, base + SCD_CODEC);
	writel(0x1a1f7 | (mb_height < 120 ? BIT(16) : 0), base + SCD_CFG);
	writel(1, base + SCD_8);
	writel(3, base + SCD_C);

	writel(CFG0_DECODE | (ctx->dst_fmt.width / 16 * mb_height - 1),
	       base + VDH_CFG0);
	writel(CFG1_H264, base + VDH_CFG1);
	writel(ctx->msg_dma + PIC_MSG_OFFSET, base + VDH_PIC_MSG);
	writel(ctx->msg_dma, base + VDH_UP_MSG);
	writel(ctx->stream_dma, base + VDH_STREAM);
	for (i = 0; i < 7; i++)
		writel(0x00300c03, base + VDH_BUS_CFG(i));
	writel(dst->tiled_dma, base + VDH_YADDR);
	writel(vdh_tiled_stride(ctx) * 16, base + VDH_YSTRIDE);
	writel(vdh_tiled_luma_size(ctx), base + VDH_UVOFFSET);
	writel(0, base + VDH_HEAD_OFFSET);
	writel(0, base + VDH_PPFD_ADDR);
	writel(0, base + VDH_PPFD_LEN);
	writel(0, base + VDH_REF_TYPE);
	writel(2, base + VDH_FRAME_ONLY);
	writel(0xaaaaaaaa, base + VDH_9C);
	writel(~0, base + VDH_INT_CLEAR);
	writel(~1, base + VDH_INT_MASK);

	schedule_delayed_work(&vdh->watchdog, msecs_to_jiffies(VDH_TIMEOUT_MS));
	writel(0, base + VDH_START);
	writel(1, base + VDH_START);
	writel(0, base + VDH_START);
}

static void vdh_device_run(void *priv)
{
	struct vdh_ctx *ctx = priv;
	struct vdh_dev *vdh = ctx->vdh;
	struct vb2_v4l2_buffer *src = v4l2_m2m_next_src_buf(ctx->fh.m2m_ctx);
	struct vb2_v4l2_buffer *dst = v4l2_m2m_next_dst_buf(ctx->fh.m2m_ctx);
	struct vdh_buffer *buf = to_vdh_buffer(&dst->vb2_buf);
	struct media_request *req = src->vb2_buf.req_obj.req;
	bool last = !(src->flags & V4L2_BUF_FLAG_M2M_HOLD_CAPTURE_BUF);

	v4l2_ctrl_request_setup(req, &ctx->hdl);
	mutex_lock(ctx->hdl.lock);
	if (ctx->fh.m2m_ctx->new_frame) {
		v4l2_m2m_buf_copy_metadata(src, dst);
		ctx->num_slices = 0;
		ctx->stream_used = 0;
		ctx->error = false;
		vdh_write_picture(ctx, buf);
	}
	if (!ctx->error && vdh_write_slice(ctx, src))
		ctx->error = true;
	mutex_unlock(ctx->hdl.lock);
	v4l2_ctrl_request_complete(req, &ctx->hdl);

	if (last && !ctx->error)
		vdh_start(ctx, buf);
	else
		v4l2_m2m_buf_done_and_job_finish(vdh->m2m_dev, ctx->fh.m2m_ctx,
						 ctx->error ? VB2_BUF_STATE_ERROR :
							      VB2_BUF_STATE_DONE);
}

static irqreturn_t vdh_irq(int irq, void *data)
{
	struct vdh_dev *vdh = data;
	u32 state = readl(vdh->base + VDH_INT_STATE);

	if (!(state & INT_DONE))
		return IRQ_NONE;
	writel(~0, vdh->base + VDH_INT_CLEAR);
	/* If the watchdog runs already, the job is its to finish. */
	if (!cancel_delayed_work(&vdh->watchdog))
		return IRQ_HANDLED;
	vdh->int_state = state;
	return IRQ_WAKE_THREAD;
}

static irqreturn_t vdh_irq_thread(int irq, void *data)
{
	struct vdh_dev *vdh = data;
	struct vdh_ctx *ctx = v4l2_m2m_get_curr_priv(vdh->m2m_dev);
	struct vb2_v4l2_buffer *dst = v4l2_m2m_next_dst_buf(ctx->fh.m2m_ctx);
	u32 mbs = ctx->dst_fmt.width / 16 * ctx->dst_fmt.height / 16;
	u32 num = FIELD_GET(INT_NUM_SEGMENTS, vdh->int_state);
	const __le32 *up = ctx->msg;
	u32 i, good = 0;

	/* The VDH reports the ranges of macroblocks it decoded. */
	for (i = 0; i < min(num, MAX_SEGMENTS); i++)
		good += (le32_to_cpu(up[4 * i + 2]) & 0xffff) -
			(le32_to_cpu(up[4 * i + 1]) & 0xffff) + 1;
	if (good != mbs)
		dev_dbg(vdh->dev, "%u of %u macroblocks decoded\n", good, mbs);

	vdh_convert(ctx, to_vdh_buffer(&dst->vb2_buf));
	v4l2_m2m_buf_done_and_job_finish(vdh->m2m_dev, ctx->fh.m2m_ctx,
					 good == mbs ? VB2_BUF_STATE_DONE :
						       VB2_BUF_STATE_ERROR);
	return IRQ_HANDLED;
}

static void vdh_watchdog(struct work_struct *work)
{
	struct vdh_dev *vdh = container_of(to_delayed_work(work),
					   struct vdh_dev, watchdog);
	struct vdh_ctx *ctx = v4l2_m2m_get_curr_priv(vdh->m2m_dev);

	if (!ctx)
		return;
	dev_err(vdh->dev, "decoding timed out, state %#x\n",
		readl(vdh->base + VDH_INT_STATE));
	vdh_reset(vdh);
	v4l2_m2m_buf_done_and_job_finish(vdh->m2m_dev, ctx->fh.m2m_ctx,
					 VB2_BUF_STATE_ERROR);
}

static const struct v4l2_m2m_ops vdh_m2m_ops = {
	.device_run = vdh_device_run,
};

static int vdh_try_ctrl(struct v4l2_ctrl *ctrl)
{
	struct vdh_ctx *ctx = container_of(ctrl->handler, struct vdh_ctx, hdl);
	const struct v4l2_ctrl_h264_sps *sps = ctrl->p_new.p_h264_sps;

	if (ctrl->id != V4L2_CID_STATELESS_H264_SPS)
		return 0;
	if (sps->chroma_format_idc != 1 || sps->bit_depth_luma_minus8 ||
	    sps->bit_depth_chroma_minus8 ||
	    !(sps->flags & V4L2_H264_SPS_FLAG_FRAME_MBS_ONLY))
		return -EINVAL;
	/* The buffers must hold the picture that the bitstream describes. */
	if (vb2_is_busy(v4l2_m2m_get_dst_vq(ctx->fh.m2m_ctx)) &&
	    ((sps->pic_width_in_mbs_minus1 + 1) * 16 != ctx->dst_fmt.width ||
	     (sps->pic_height_in_map_units_minus1 + 1) * 16 != ctx->dst_fmt.height))
		return -EINVAL;
	return 0;
}

static const struct v4l2_ctrl_ops vdh_ctrl_ops = {
	.try_ctrl = vdh_try_ctrl,
};

static const struct v4l2_ctrl_h264_sps vdh_default_sps = {
	.chroma_format_idc = 1,
	.flags = V4L2_H264_SPS_FLAG_FRAME_MBS_ONLY,
};

static const struct v4l2_ctrl_config vdh_ctrls[NUM_CTRLS] = {
	[CTRL_SPS] = {
		.id = V4L2_CID_STATELESS_H264_SPS,
		.ops = &vdh_ctrl_ops,
		.p_def.p_const = &vdh_default_sps,
	},
	[CTRL_PPS] = { .id = V4L2_CID_STATELESS_H264_PPS },
	[CTRL_SCALING] = { .id = V4L2_CID_STATELESS_H264_SCALING_MATRIX },
	[CTRL_SLICE] = { .id = V4L2_CID_STATELESS_H264_SLICE_PARAMS },
	[CTRL_WEIGHTS] = { .id = V4L2_CID_STATELESS_H264_PRED_WEIGHTS },
	[CTRL_DECODE] = { .id = V4L2_CID_STATELESS_H264_DECODE_PARAMS },
	[CTRL_MODE] = {
		.id = V4L2_CID_STATELESS_H264_DECODE_MODE,
		.max = V4L2_STATELESS_H264_DECODE_MODE_SLICE_BASED,
		.def = V4L2_STATELESS_H264_DECODE_MODE_SLICE_BASED,
	},
	[CTRL_START_CODE] = {
		.id = V4L2_CID_STATELESS_H264_START_CODE,
		.max = V4L2_STATELESS_H264_START_CODE_NONE,
		.def = V4L2_STATELESS_H264_START_CODE_NONE,
	},
	[CTRL_PROFILE] = {
		.id = V4L2_CID_MPEG_VIDEO_H264_PROFILE,
		.max = V4L2_MPEG_VIDEO_H264_PROFILE_HIGH,
		.menu_skip_mask = BIT(V4L2_MPEG_VIDEO_H264_PROFILE_BASELINE) |
				  BIT(V4L2_MPEG_VIDEO_H264_PROFILE_EXTENDED),
		.min = V4L2_MPEG_VIDEO_H264_PROFILE_CONSTRAINED_BASELINE,
		.def = V4L2_MPEG_VIDEO_H264_PROFILE_MAIN,
	},
};

static void vdh_fill_dst_fmt(struct v4l2_pix_format *f, u32 width, u32 height)
{
	f->pixelformat = V4L2_PIX_FMT_NV12;
	f->width = width;
	f->height = height;
	f->field = V4L2_FIELD_NONE;
	/* 64 bytes are the stride unit of the GPU and of the detiling. */
	f->bytesperline = ALIGN(width, 64);
	f->sizeimage = f->bytesperline * height * 3 / 2;
}

static void vdh_try_src_fmt(struct v4l2_pix_format *f)
{
	f->pixelformat = V4L2_PIX_FMT_H264_SLICE;
	f->width = ALIGN(clamp(f->width, VDH_MIN_SIZE, VDH_MAX_WIDTH), 16);
	f->height = ALIGN(clamp(f->height, VDH_MIN_SIZE, VDH_MAX_HEIGHT), 16);
	f->field = V4L2_FIELD_NONE;
	f->bytesperline = 0;
	f->sizeimage = clamp(f->sizeimage, f->width * f->height / 2,
			     VDH_MAX_WIDTH * VDH_MAX_HEIGHT);
}

static int vdh_querycap(struct file *file, void *priv,
			struct v4l2_capability *cap)
{
	strscpy(cap->driver, VDH_NAME, sizeof(cap->driver));
	strscpy(cap->card, VDH_NAME, sizeof(cap->card));
	return 0;
}

static int vdh_enum_src(struct file *file, void *priv, struct v4l2_fmtdesc *f)
{
	if (f->index)
		return -EINVAL;
	f->pixelformat = V4L2_PIX_FMT_H264_SLICE;
	return 0;
}

static int vdh_enum_dst(struct file *file, void *priv, struct v4l2_fmtdesc *f)
{
	if (f->index)
		return -EINVAL;
	f->pixelformat = V4L2_PIX_FMT_NV12;
	return 0;
}

static int vdh_enum_framesizes(struct file *file, void *priv,
			       struct v4l2_frmsizeenum *f)
{
	if (f->index || f->pixel_format != V4L2_PIX_FMT_H264_SLICE)
		return -EINVAL;
	f->type = V4L2_FRMSIZE_TYPE_STEPWISE;
	f->stepwise.min_width = VDH_MIN_SIZE;
	f->stepwise.max_width = VDH_MAX_WIDTH;
	f->stepwise.step_width = 16;
	f->stepwise.min_height = VDH_MIN_SIZE;
	f->stepwise.max_height = VDH_MAX_HEIGHT;
	f->stepwise.step_height = 16;
	return 0;
}

static int vdh_g_src(struct file *file, void *priv, struct v4l2_format *f)
{
	f->fmt.pix = file_to_ctx(file)->src_fmt;
	return 0;
}

static int vdh_g_dst(struct file *file, void *priv, struct v4l2_format *f)
{
	f->fmt.pix = file_to_ctx(file)->dst_fmt;
	return 0;
}

static int vdh_try_src(struct file *file, void *priv, struct v4l2_format *f)
{
	vdh_try_src_fmt(&f->fmt.pix);
	return 0;
}

static int vdh_s_src(struct file *file, void *priv, struct v4l2_format *f)
{
	struct vdh_ctx *ctx = file_to_ctx(file);
	struct v4l2_m2m_ctx *m2m = ctx->fh.m2m_ctx;

	if (vb2_is_streaming(v4l2_m2m_get_src_vq(m2m)) ||
	    vb2_is_busy(v4l2_m2m_get_dst_vq(m2m)))
		return -EBUSY;
	vdh_try_src_fmt(&f->fmt.pix);
	ctx->src_fmt = f->fmt.pix;
	ctx->dst_fmt = f->fmt.pix;	/* colorimetry */
	vdh_fill_dst_fmt(&ctx->dst_fmt, f->fmt.pix.width, f->fmt.pix.height);
	return 0;
}

/* The CPU reads the bitstream, and often the pictures: always use cached memory. */
static int vdh_reqbufs(struct file *file, void *priv,
		       struct v4l2_requestbuffers *rb)
{
	rb->flags |= V4L2_MEMORY_FLAG_NON_COHERENT;
	return v4l2_m2m_ioctl_reqbufs(file, priv, rb);
}

static int vdh_create_bufs(struct file *file, void *priv,
			   struct v4l2_create_buffers *create)
{
	create->flags |= V4L2_MEMORY_FLAG_NON_COHERENT;
	return v4l2_m2m_ioctl_create_bufs(file, priv, create);
}

static const struct v4l2_ioctl_ops vdh_ioctl_ops = {
	.vidioc_querycap		= vdh_querycap,
	.vidioc_enum_framesizes		= vdh_enum_framesizes,

	/* The bitstream format decides everything about the decoded one. */
	.vidioc_enum_fmt_vid_cap	= vdh_enum_dst,
	.vidioc_g_fmt_vid_cap		= vdh_g_dst,
	.vidioc_try_fmt_vid_cap		= vdh_g_dst,
	.vidioc_s_fmt_vid_cap		= vdh_g_dst,

	.vidioc_enum_fmt_vid_out	= vdh_enum_src,
	.vidioc_g_fmt_vid_out		= vdh_g_src,
	.vidioc_try_fmt_vid_out		= vdh_try_src,
	.vidioc_s_fmt_vid_out		= vdh_s_src,

	.vidioc_reqbufs			= vdh_reqbufs,
	.vidioc_querybuf		= v4l2_m2m_ioctl_querybuf,
	.vidioc_qbuf			= v4l2_m2m_ioctl_qbuf,
	.vidioc_dqbuf			= v4l2_m2m_ioctl_dqbuf,
	.vidioc_prepare_buf		= v4l2_m2m_ioctl_prepare_buf,
	.vidioc_create_bufs		= vdh_create_bufs,
	.vidioc_expbuf			= v4l2_m2m_ioctl_expbuf,
	.vidioc_streamon		= v4l2_m2m_ioctl_streamon,
	.vidioc_streamoff		= v4l2_m2m_ioctl_streamoff,

	.vidioc_try_decoder_cmd		= v4l2_m2m_ioctl_stateless_try_decoder_cmd,
	.vidioc_decoder_cmd		= v4l2_m2m_ioctl_stateless_decoder_cmd,

	.vidioc_subscribe_event		= v4l2_ctrl_subscribe_event,
	.vidioc_unsubscribe_event	= v4l2_event_unsubscribe,
};

static struct v4l2_pix_format *vdh_queue_fmt(struct vb2_queue *vq)
{
	struct vdh_ctx *ctx = vb2_get_drv_priv(vq);

	return V4L2_TYPE_IS_OUTPUT(vq->type) ? &ctx->src_fmt : &ctx->dst_fmt;
}

static int vdh_queue_setup(struct vb2_queue *vq, unsigned int *nbufs,
			   unsigned int *nplanes, unsigned int sizes[],
			   struct device *alloc_devs[])
{
	u32 size = vdh_queue_fmt(vq)->sizeimage;

	if (*nplanes)
		return sizes[0] < size ? -EINVAL : 0;
	sizes[0] = size;
	*nplanes = 1;
	return 0;
}

static void vdh_buf_cleanup(struct vb2_buffer *vb)
{
	struct vdh_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);
	struct vdh_buffer *buf = to_vdh_buffer(vb);
	int i;

	if (V4L2_TYPE_IS_OUTPUT(vb->type))
		return;
	for (i = 0; i < ARRAY_SIZE(ctx->slots); i++)
		if (ctx->slots[i] == buf)
			ctx->slots[i] = NULL;
	if (buf->tiled)
		dma_free_noncoherent(ctx->vdh->dev, buf->tiled_size, buf->tiled,
				     buf->tiled_dma, DMA_FROM_DEVICE);
	if (buf->mv)
		dma_free_coherent(ctx->vdh->dev, buf->mv_size, buf->mv,
				  buf->mv_dma);
	buf->tiled = NULL;
	buf->mv = NULL;
}

static int vdh_buf_init(struct vb2_buffer *vb)
{
	struct vdh_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);
	struct vdh_buffer *buf = to_vdh_buffer(vb);

	if (V4L2_TYPE_IS_OUTPUT(vb->type))
		return 0;
	/* Cached: the CPU reads all of it. */
	buf->tiled_size = PAGE_ALIGN(vdh_tiled_luma_size(ctx) * 3 / 2);
	buf->tiled = dma_alloc_noncoherent(ctx->vdh->dev, buf->tiled_size,
					   &buf->tiled_dma, DMA_FROM_DEVICE,
					   GFP_KERNEL | __GFP_NOWARN);
	buf->mv_size = ctx->dst_fmt.width / 16 * ctx->dst_fmt.height / 16 * 64 + 128;
	buf->mv = dma_alloc_coherent(ctx->vdh->dev, buf->mv_size, &buf->mv_dma,
				     GFP_KERNEL);
	if (!buf->tiled || !buf->mv) {
		vdh_buf_cleanup(vb);
		return -ENOMEM;
	}
	return 0;
}

static int vdh_buf_out_validate(struct vb2_buffer *vb)
{
	to_vb2_v4l2_buffer(vb)->field = V4L2_FIELD_NONE;
	return 0;
}

static int vdh_buf_prepare(struct vb2_buffer *vb)
{
	u32 size = vdh_queue_fmt(vb->vb2_queue)->sizeimage;

	if (V4L2_TYPE_IS_OUTPUT(vb->type))
		return 0;
	if (vb2_plane_size(vb, 0) < size || !vb2_plane_vaddr(vb, 0))
		return -EINVAL;
	vb2_set_plane_payload(vb, 0, size);
	return 0;
}

static void vdh_buf_queue(struct vb2_buffer *vb)
{
	struct vdh_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);

	v4l2_m2m_buf_queue(ctx->fh.m2m_ctx, to_vb2_v4l2_buffer(vb));
}

static void vdh_buf_request_complete(struct vb2_buffer *vb)
{
	struct vdh_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);

	v4l2_ctrl_request_complete(vb->req_obj.req, &ctx->hdl);
}

static void vdh_return_buffers(struct vb2_queue *vq, enum vb2_buffer_state state)
{
	struct vdh_ctx *ctx = vb2_get_drv_priv(vq);
	struct vb2_v4l2_buffer *vbuf;

	while ((vbuf = V4L2_TYPE_IS_OUTPUT(vq->type) ?
		       v4l2_m2m_src_buf_remove(ctx->fh.m2m_ctx) :
		       v4l2_m2m_dst_buf_remove(ctx->fh.m2m_ctx))) {
		v4l2_ctrl_request_complete(vbuf->vb2_buf.req_obj.req, &ctx->hdl);
		v4l2_m2m_buf_done(vbuf, state);
	}
}

static int vdh_start_streaming(struct vb2_queue *vq, unsigned int count)
{
	struct vdh_ctx *ctx = vb2_get_drv_priv(vq);
	struct device *dev = ctx->vdh->dev;

	if (!V4L2_TYPE_IS_OUTPUT(vq->type))
		return 0;

	ctx->msg = dma_alloc_coherent(dev, MSG_SIZE, &ctx->msg_dma, GFP_KERNEL);
	/* H.264 A.3.1: a picture has at most half of its raw size. */
	ctx->stream_size = PAGE_ALIGN(ctx->src_fmt.width * ctx->src_fmt.height);
	ctx->stream = dma_alloc_coherent(dev, ctx->stream_size,
					 &ctx->stream_dma, GFP_KERNEL);
	if (ctx->msg && ctx->stream)
		return 0;

	if (ctx->msg)
		dma_free_coherent(dev, MSG_SIZE, ctx->msg, ctx->msg_dma);
	if (ctx->stream)
		dma_free_coherent(dev, ctx->stream_size, ctx->stream,
				  ctx->stream_dma);
	vdh_return_buffers(vq, VB2_BUF_STATE_QUEUED);
	return -ENOMEM;
}

static void vdh_stop_streaming(struct vb2_queue *vq)
{
	struct vdh_ctx *ctx = vb2_get_drv_priv(vq);
	struct device *dev = ctx->vdh->dev;

	vdh_return_buffers(vq, VB2_BUF_STATE_ERROR);
	if (!V4L2_TYPE_IS_OUTPUT(vq->type))
		return;
	dma_free_coherent(dev, MSG_SIZE, ctx->msg, ctx->msg_dma);
	dma_free_coherent(dev, ctx->stream_size, ctx->stream, ctx->stream_dma);
}

static const struct vb2_ops vdh_vb2_ops = {
	.queue_setup		= vdh_queue_setup,
	.buf_init		= vdh_buf_init,
	.buf_cleanup		= vdh_buf_cleanup,
	.buf_out_validate	= vdh_buf_out_validate,
	.buf_prepare		= vdh_buf_prepare,
	.buf_queue		= vdh_buf_queue,
	.buf_request_complete	= vdh_buf_request_complete,
	.start_streaming	= vdh_start_streaming,
	.stop_streaming		= vdh_stop_streaming,
};

static int vdh_queue_init(void *priv, struct vb2_queue *src,
			  struct vb2_queue *dst)
{
	struct vdh_ctx *ctx = priv;
	int ret;

	src->type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	src->supports_requests = true;
	/*
	 * Requests are optional: a browser's sandbox may give the decoder
	 * process the video device only, without the media device. It then has
	 * to wait for each slice before it sets the controls of the next one.
	 */
	src->subsystem_flags = VB2_V4L2_FL_SUPPORTS_M2M_HOLD_CAPTURE_BUF;
	dst->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	src->io_modes = dst->io_modes = VB2_MMAP | VB2_DMABUF;
	src->allow_cache_hints = dst->allow_cache_hints = 1;
	src->drv_priv = dst->drv_priv = ctx;
	src->buf_struct_size = dst->buf_struct_size = sizeof(struct vdh_buffer);
	src->ops = dst->ops = &vdh_vb2_ops;
	src->mem_ops = dst->mem_ops = &vb2_dma_contig_memops;
	src->timestamp_flags = dst->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	src->lock = dst->lock = &ctx->vdh->lock;
	src->dev = dst->dev = ctx->vdh->dev;

	ret = vb2_queue_init(src);
	return ret ?: vb2_queue_init(dst);
}

static int vdh_open(struct file *file)
{
	struct vdh_dev *vdh = video_drvdata(file);
	struct vdh_ctx *ctx;
	int i, ret;

	ctx = kzalloc_obj(*ctx);
	if (!ctx)
		return -ENOMEM;
	ctx->vdh = vdh;
	v4l2_fh_init(&ctx->fh, &vdh->vfd);

	v4l2_ctrl_handler_init(&ctx->hdl, NUM_CTRLS);
	for (i = 0; i < NUM_CTRLS; i++)
		ctx->ctrls[i] = v4l2_ctrl_new_custom(&ctx->hdl, &vdh_ctrls[i], NULL);
	ret = ctx->hdl.error;
	if (ret)
		goto err_ctrls;
	ctx->fh.ctrl_handler = &ctx->hdl;

	ctx->src_fmt.colorspace = V4L2_COLORSPACE_REC709;
	vdh_try_src_fmt(&ctx->src_fmt);
	ctx->dst_fmt = ctx->src_fmt;
	vdh_fill_dst_fmt(&ctx->dst_fmt, ctx->src_fmt.width, ctx->src_fmt.height);

	ctx->fh.m2m_ctx = v4l2_m2m_ctx_init(vdh->m2m_dev, ctx, vdh_queue_init);
	if (IS_ERR(ctx->fh.m2m_ctx)) {
		ret = PTR_ERR(ctx->fh.m2m_ctx);
		goto err_ctrls;
	}
	v4l2_ctrl_handler_setup(&ctx->hdl);
	v4l2_fh_add(&ctx->fh, file);
	return 0;

err_ctrls:
	v4l2_ctrl_handler_free(&ctx->hdl);
	v4l2_fh_exit(&ctx->fh);
	kfree(ctx);
	return ret;
}

static int vdh_release(struct file *file)
{
	struct vdh_ctx *ctx = file_to_ctx(file);

	v4l2_fh_del(&ctx->fh, file);
	mutex_lock(&ctx->vdh->lock);
	v4l2_m2m_ctx_release(ctx->fh.m2m_ctx);
	mutex_unlock(&ctx->vdh->lock);
	v4l2_ctrl_handler_free(&ctx->hdl);
	v4l2_fh_exit(&ctx->fh);
	kfree(ctx);
	return 0;
}

static const struct v4l2_file_operations vdh_fops = {
	.owner		= THIS_MODULE,
	.open		= vdh_open,
	.release	= vdh_release,
	.poll		= v4l2_m2m_fop_poll,
	.unlocked_ioctl	= video_ioctl2,
	.mmap		= v4l2_m2m_fop_mmap,
};

static const struct media_device_ops vdh_media_ops = {
	.req_validate	= vb2_request_validate,
	.req_queue	= v4l2_m2m_request_queue,
};

static int vdh_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct vdh_dev *vdh;
	int irq, ret;

	vdh = devm_kzalloc(dev, sizeof(*vdh), GFP_KERNEL);
	if (!vdh)
		return -ENOMEM;
	vdh->dev = dev;
	platform_set_drvdata(pdev, vdh);
	mutex_init(&vdh->lock);
	INIT_DELAYED_WORK(&vdh->watchdog, vdh_watchdog);

	vdh->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(vdh->base))
		return PTR_ERR(vdh->base);
	vdh->clk = devm_clk_get_enabled(dev, NULL);
	if (IS_ERR(vdh->clk))
		return PTR_ERR(vdh->clk);
	vdh->rst = devm_reset_control_array_get_exclusive(dev);
	if (IS_ERR(vdh->rst))
		return PTR_ERR(vdh->rst);
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;
	vb2_dma_contig_set_max_seg_size(dev, DMA_BIT_MASK(32));
	vdh_reset(vdh);

	vdh->scratch = dmam_alloc_coherent(dev, SCRATCH_SIZE, &vdh->scratch_dma,
					   GFP_KERNEL);
	if (!vdh->scratch)
		return -ENOMEM;
	memcpy(vdh->scratch + SCRATCH_CABAC, vdh_cabac_table,
	       sizeof(vdh_cabac_table));

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;
	ret = devm_request_threaded_irq(dev, irq, vdh_irq, vdh_irq_thread, 0,
					VDH_NAME, vdh);
	if (ret)
		return ret;

	strscpy(vdh->mdev.model, VDH_NAME, sizeof(vdh->mdev.model));
	vdh->mdev.dev = dev;
	vdh->mdev.ops = &vdh_media_ops;
	media_device_init(&vdh->mdev);
	vdh->v4l2_dev.mdev = &vdh->mdev;
	ret = v4l2_device_register(dev, &vdh->v4l2_dev);
	if (ret)
		goto err_media;
	vdh->m2m_dev = v4l2_m2m_init(&vdh_m2m_ops);
	if (IS_ERR(vdh->m2m_dev)) {
		ret = PTR_ERR(vdh->m2m_dev);
		goto err_v4l2;
	}

	strscpy(vdh->vfd.name, VDH_NAME, sizeof(vdh->vfd.name));
	vdh->vfd.vfl_dir = VFL_DIR_M2M;
	vdh->vfd.fops = &vdh_fops;
	vdh->vfd.ioctl_ops = &vdh_ioctl_ops;
	vdh->vfd.release = video_device_release_empty;
	vdh->vfd.device_caps = V4L2_CAP_VIDEO_M2M | V4L2_CAP_STREAMING;
	vdh->vfd.lock = &vdh->lock;
	vdh->vfd.v4l2_dev = &vdh->v4l2_dev;
	video_set_drvdata(&vdh->vfd, vdh);
	ret = video_register_device(&vdh->vfd, VFL_TYPE_VIDEO, -1);
	if (ret)
		goto err_m2m;
	ret = v4l2_m2m_register_media_controller(vdh->m2m_dev, &vdh->vfd,
						 MEDIA_ENT_F_PROC_VIDEO_DECODER);
	if (ret)
		goto err_video;
	ret = media_device_register(&vdh->mdev);
	if (ret)
		goto err_mc;
	return 0;

err_mc:
	v4l2_m2m_unregister_media_controller(vdh->m2m_dev);
err_video:
	video_unregister_device(&vdh->vfd);
err_m2m:
	v4l2_m2m_release(vdh->m2m_dev);
err_v4l2:
	v4l2_device_unregister(&vdh->v4l2_dev);
err_media:
	media_device_cleanup(&vdh->mdev);
	return ret;
}

static void vdh_remove(struct platform_device *pdev)
{
	struct vdh_dev *vdh = platform_get_drvdata(pdev);

	media_device_unregister(&vdh->mdev);
	v4l2_m2m_unregister_media_controller(vdh->m2m_dev);
	video_unregister_device(&vdh->vfd);
	cancel_delayed_work_sync(&vdh->watchdog);
	v4l2_m2m_release(vdh->m2m_dev);
	v4l2_device_unregister(&vdh->v4l2_dev);
	media_device_cleanup(&vdh->mdev);
}

static const struct of_device_id vdh_of_match[] = {
	{ .compatible = "hisilicon,hi3798cv200-vdh" },
	{ }
};
MODULE_DEVICE_TABLE(of, vdh_of_match);

static struct platform_driver vdh_driver = {
	.probe	= vdh_probe,
	.remove	= vdh_remove,
	.driver	= {
		.name		= VDH_NAME,
		.of_match_table	= vdh_of_match,
	},
};
module_platform_driver(vdh_driver);

MODULE_DESCRIPTION("HiSilicon Hi3798CV200 video decoder driver");
MODULE_LICENSE("GPL");
