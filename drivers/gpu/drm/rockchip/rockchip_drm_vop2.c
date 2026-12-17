// SPDX-License-Identifier: (GPL-2.0+ OR MIT)
/*
 * Copyright (c) 2020 Rockchip Electronics Co., Ltd.
 * Author: Andy Yan <andy.yan@rock-chips.com>
 */
#include <drm/drm.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_uapi.h>
#include <drm/drm_blend.h>
#include <drm/drm_crtc.h>
#include <drm/drm_debugfs.h>
#include <drm/drm_flip_work.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_plane_helper.h>
#include <drm/drm_probe_helper.h>

#include <drm/drm_writeback.h>
#ifdef CONFIG_DRM_ANALOGIX_DP
#include <drm/bridge/analogix_dp.h>
#endif
#include <dt-bindings/display/rockchip_vop.h>

#include <linux/fixp-arith.h>
#include <linux/jiffies.h>
#include <linux/iopoll.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/clk/clk-conf.h>
#include <linux/iopoll.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_graph.h>
#include <linux/pm_runtime.h>
#include <linux/component.h>
#include <linux/regmap.h>
#include <linux/reset.h>
#include <linux/mfd/syscon.h>
#include <linux/delay.h>
#include <linux/swab.h>
#include <linux/sort.h>
#include <linux/rockchip/cpu.h>
#include <linux/workqueue.h>
#include <linux/types.h>
#include <soc/rockchip/rockchip_csu.h>
#include <soc/rockchip/rockchip_dmc.h>
#include <soc/rockchip/rockchip_opp_select.h>
#include <soc/rockchip/rockchip_system_monitor.h>
#include <soc/rockchip/rockchip-system-status.h>
#include <uapi/linux/videodev2.h>

#include <../drivers/devfreq/governor.h>
#include "../drm_crtc_internal.h"
#include "../drm_internal.h"

#include "rockchip_drm_drv.h"
#include "rockchip_drm_gem.h"
#include "rockchip_drm_fb.h"
#include "rockchip_drm_vop.h"
#include "rockchip_drm_crc.h"
#include "rockchip_vop_reg.h"
#include "rockchip_post_csc.h"

#define _REG_SET(vop2, name, off, reg, mask, v, relaxed) \
		vop2_mask_write(vop2, off + reg.offset, mask, reg.shift, v, reg.write_mask, relaxed)

#define REG_SET(x, name, off, reg, v, relaxed) \
		_REG_SET(x, name, off, reg, reg.mask, v, relaxed)
#define REG_SET_MASK(x, name, off, reg, mask, v, relaxed) \
		_REG_SET(x, name, off, reg, reg.mask & mask, v, relaxed)

#define REG_GET(reg_base, reg) ((readl(reg_base + reg.offset) >> reg.shift) & reg.mask)

#define VOP_CLUSTER_SET(x, win, name, v) \
	do { \
		if (win->regs->cluster) \
			REG_SET(x, name, 0, win->regs->cluster->name, v, true); \
	} while (0)

#define VOP_CLUSTER_SET64(x, win, name, v) \
	do { \
		u64 __v = (v); \
		if (win->regs->cluster) { \
			REG_SET(x, name, 0, win->regs->cluster->name, lower_32_bits(__v), true); \
			REG_SET(x, name##_high, 0, win->regs->cluster->name##_high, upper_32_bits(__v), true); \
		} \
	} while (0)

#define VOP_AFBC_SET(x, win, name, v) \
	do { \
		if (win->regs->afbc) \
			REG_SET(x, name, win->offset, win->regs->afbc->name, v, true); \
	} while (0)

#define VOP_AFBC_SET64(x, win, name, v) \
	do { \
		u64 __v = (v); \
		if (win->regs->afbc) { \
			REG_SET(x, name, win->offset, win->regs->afbc->name, lower_32_bits(__v), true); \
			REG_SET(x, name##_high, win->offset, win->regs->afbc->name##_high, upper_32_bits(__v), true); \
		} \
	} while (0)

#define VOP_WIN_SET(x, win, name, v) \
		REG_SET(x, name, win->offset, VOP_WIN_NAME(win, name), v, true)

#define VOP_WIN_SET64(x, win, name, v) \
	do { \
		u64 __v = (v); \
		REG_SET(x, name, win->offset, VOP_WIN_NAME(win, name), lower_32_bits(__v), true); \
		REG_SET(x, name##_high, win->offset, VOP_WIN_NAME(win, name##_high), upper_32_bits(__v), true); \
	} while (0)

#define VOP_SCL_SET(x, win, name, v) \
	do { \
		if (win->regs->scl) \
			REG_SET(x, name, win->offset, win->regs->scl->name, v, true); \
	} while (0)

#define VOP_CTRL_SET(x, name, v) \
		REG_SET(x, name, 0, (x)->data->ctrl->name, v, false)

#define VOP_CTRL_SET64(x, name, v) \
	do { \
		u64 __v = (v); \
		REG_SET(x, name, 0, (x)->data->ctrl->name, lower_32_bits(__v), false); \
		REG_SET(x, name##_high, 0, (x)->data->ctrl->name##_high, upper_32_bits(__v), false); \
	} while (0)

#define VOP_CTRL_GET(x, name) vop2_read_reg(x, 0, &(x)->data->ctrl->name)

#define VOP_INTR_GET(vop2, name) \
		vop2_read_reg(vop2, 0, &vop2->data->ctrl->name)

#define VOP_INTR_SET(vop2, intr, name, v) \
		REG_SET(vop2, name, 0, intr->name, v, false)

#define VOP_MODULE_SET(vop2, module, name, v) \
		REG_SET(vop2, name, 0, module->regs->name, v, false)

/* CRC block register access (works for both VP and win CRC blocks) */
#define VOP_CRC_SET(vop2, crc, name, v) \
		REG_SET(vop2, name, 0, crc->name, v, false)

/* indexed variant for per-region registers */
#define VOP_CRC_SET_I(vop2, crc, name, i, v) \
		REG_SET(vop2, name, 0, crc->name[i], v, false)

#define VOP_MODULE_SET64(vop2, module, name, v) \
	do { \
		u64 __v = (v); \
		REG_SET(vop2, name, 0, module->regs->name, lower_32_bits(__v), false); \
		REG_SET(vop2, name##_high, 0, module->regs->name##_high, upper_32_bits(__v), false); \
	} while (0)

#define VOP_WIN_DATA_SET(vop2, win_data, name, v) \
		REG_SET(vop2, name, 0, win_data->name, v, false)

#define VOP_INTR_SET_MASK(vop2, intr, name, mask, v) \
		REG_SET_MASK(vop2, name, 0, intr->name, mask, v, false)

#define VOP_INTR_SET_TYPE(vop2, intr, name, type, v) \
	do { \
		int i, reg = 0, mask = 0; \
		for (i = 0; i < intr->nintrs; i++) { \
			if (intr->intrs[i] & type) { \
				reg |= (v) << i; \
				mask |= 1 << i; \
			} \
		} \
		VOP_INTR_SET_MASK(vop2, intr, name, mask, reg); \
	} while (0)

#define VOP_INTR_GET_TYPE(vop2, intr, name, type) \
		vop2_get_intr_type(vop2, intr, &intr->name, type)

#define VOP_MODULE_GET(x, module, name) \
		vop2_read_reg(x, 0, &module->regs->name)

#define VOP_WIN_DATA_GET(x, win_data, name) \
		vop2_read_reg(x, 0, &win_data->name)

#define VOP_WIN_GET(vop2, win, name) \
		vop2_read_reg(vop2, win->offset, &VOP_WIN_NAME(win, name))

#define VOP_WIN_GET_REG_BAK(vop2, win, name) \
			vop2_read_reg_bak(vop2, win->offset, &VOP_WIN_NAME(win, name))

#define VOP_WIN_NAME(win, name) \
		(vop2_get_win_regs(win, &win->regs->name)->name)

#define VOP_WIN_TO_INDEX(vop2_win) \
	((vop2_win) - (vop2_win)->vop2->win)

#define VOP_GRF_SET(vop2, grf, reg, v) \
	do { \
		if (vop2->data->grf) { \
			vop2_grf_writel(vop2->grf, vop2->data->grf->reg, v); \
		} \
	} while (0)

#define to_vop2_win(x) container_of(x, struct vop2_win, base)
#define to_vop2_plane_state(x) container_of(x, struct vop2_plane_state, base)
#define to_wb_state(x) container_of(x, struct vop2_wb_connector_state, base)
#define output_if_is_hdmi(x)		(x & (VOP_OUTPUT_IF_HDMI0 | VOP_OUTPUT_IF_HDMI1))
#define output_if_is_dp(x)		(x & (VOP_OUTPUT_IF_DP0 | VOP_OUTPUT_IF_DP1 | VOP_OUTPUT_IF_DP2))
#define output_if_is_edp(x)		(x & (VOP_OUTPUT_IF_eDP0 | VOP_OUTPUT_IF_eDP1))
#define output_if_is_mipi(x)		(x & (VOP_OUTPUT_IF_MIPI0 | VOP_OUTPUT_IF_MIPI1))
#define output_if_is_lvds(x)		(x & (VOP_OUTPUT_IF_LVDS0 | VOP_OUTPUT_IF_LVDS1))
#define output_if_is_dpi(x)		(x & (VOP_OUTPUT_IF_BT656 | VOP_OUTPUT_IF_BT1120 | \
					      VOP_OUTPUT_IF_RGB))

/*
 * max two jobs a time, one is running(writing back),
 * another one will run in next frame.
 */
#define VOP2_WB_JOB_MAX      2
#define VOP2_SYS_AXI_BUS_NUM 2

#define VOP2_MAX_VP_OUTPUT_WIDTH	4096
/* KHZ */
#define VOP2_MAX_DCLK_RATE		600000
/* VFP seamless switch: safe margin before VOP scan line overtakes new vtotal */
#define VOP2_VFP_SAFE_MARGIN		5
/* VFP seamless switch: extra lines to extend vtotal when scan line too close */
#define VOP2_VFP_EXTEND_MARGIN		20
/*
 * When HDMI Gaming VRR is enabled, EMP packet must be sent at least
 * one frame before the actual refresh rate switch to notify the TV
 * to enter Gaming VRR mode. When HDMI Gaming VRR is disabled, the system
 * must first switch back to the base refresh rate, and then stop sending the EMP
 * packet. Considering that when the HDMI controller first enables EMP packet
 * transmission, it takes 2 vsync to take effect, and to prevent some TVs from
 * switching VRR mode too slowly in the future, the gap between the HDMI EMP packet
 * transmission switch and the actual VOP timing switch is set to 3 frames.
 */
#define VOP2_HDMI_EMP_FRAME_GAP		3

#define VOP2_READ_POLL_DELAY_US		10

#define VOP2_MAX_SYNC_GROUPS		11

enum vop2_data_format {
	VOP2_FMT_ARGB8888 = 0,
	VOP2_FMT_RGB888_YUV444,
	VOP2_FMT_RGB565,
	VOP2_FMT_XRGB101010,
	VOP2_FMT_YUV420SP,
	VOP2_FMT_YUV422SP,
	VOP2_FMT_YUV444SP,
	VOP2_FMT_YUYV422 = 8,
	VOP2_FMT_YUYV420,
	VOP2_FMT_VYUY422,
	VOP2_FMT_VYUY420,
	VOP2_FMT_YUV420SP_TILE_8x4 = 0x10,
	VOP2_FMT_YUV420SP_TILE_16x2,
	VOP2_FMT_YUV422SP_TILE_8x4,
	VOP2_FMT_YUV422SP_TILE_16x2,
	VOP2_FMT_YUV420SP_10,
	VOP2_FMT_YUV422SP_10,
	VOP2_FMT_YUV444SP_10,
};

enum vop2_afbc_format {
	VOP2_AFBC_FMT_RGB565,
	VOP2_AFBC_FMT_ARGB2101010_YUV444_10BIT = 2,
	VOP2_AFBC_FMT_YUV420_10BIT,
	VOP2_AFBC_FMT_RGB888_YUV444,
	VOP2_AFBC_FMT_ARGB8888,
	VOP2_AFBC_FMT_YUV420 = 9,
	VOP2_AFBC_FMT_YUV422 = 0xb,
	VOP2_AFBC_FMT_YUV422_10BIT = 0xe,
	VOP2_AFBC_FMT_INVALID = -1,
};

enum vop2_tiled_format {
	VOP2_TILED_8X8_FMT_YUV420SP = 0xc,
	VOP2_TILED_8X8_FMT_YUV422SP,
	VOP2_TILED_8X8_FMT_YUV444SP,
	VOP2_TILED_8X8_FMT_YUV400SP,
	VOP2_TILED_8X8_FMT_YUV420SP_10 = 0x1c,
	VOP2_TILED_8X8_FMT_YUV422SP_10,
	VOP2_TILED_8X8_FMT_YUV444SP_10,
	VOP2_TILED_8X8_FMT_YUV400SP_10,
	VOP2_TILED_FMT_INVALID = -1,
};

enum vop3_tiled_format {
	VOP3_TILED_4X4_FMT_YUV420SP = 0xc,
	VOP3_TILED_4X4_FMT_YUV422SP,
	VOP3_TILED_4X4_FMT_YUV444SP,
	VOP3_TILED_4X4_FMT_YUV400SP,
	VOP3_TILED_4X4_FMT_YUV420SP_10 = 0x1c,
	VOP3_TILED_4X4_FMT_YUV422SP_10,
	VOP3_TILED_4X4_FMT_YUV444SP_10,
	VOP3_TILED_4X4_FMT_YUV400SP_10,

	VOP3_TILED_8X8_FMT_YUV420SP = 0x2c,
	VOP3_TILED_8X8_FMT_YUV422SP,
	VOP3_TILED_8X8_FMT_YUV444SP,
	VOP3_TILED_8X8_FMT_YUV400SP,
	VOP3_TILED_8X8_FMT_YUV420SP_10 = 0x3c,
	VOP3_TILED_8X8_FMT_YUV422SP_10,
	VOP3_TILED_8X8_FMT_YUV444SP_10,
	VOP3_TILED_8X8_FMT_YUV400SP_10,

	VOP3_TILED_FMT_INVALID = -1,
};

enum vop2_hdr_lut_mode {
	VOP2_HDR_LUT_MODE_AXI,
	VOP2_HDR_LUT_MODE_AHB,
};

enum vop2_pending {
	VOP_PENDING_FB_UNREF,
};

struct pixel_shift_data {
	u64 last_crtc_update_count;
	u64 crtc_update_count;
	struct drm_crtc *crtc;
	struct delayed_work pixel_shift_work;
	bool enable;
};

struct vop2_power_domain {
	struct vop2_power_domain *parent;
	struct vop2 *vop2;
	/*
	 * @lock: protect power up/down procedure.
	 * power on take effect immediately,
	 * power down take effect by vsync.
	 * we must check power_domain_status register
	 * to make sure the power domain is down before
	 * send a power on request.
	 *
	 */
	spinlock_t lock;
	unsigned int ref_count;
	bool on;
	/* @vp_mask: Bit mask of video port of the power domain's
	 * module attached to.
	 * For example: PD_CLUSTER0 belongs to module Cluster0, it's
	 * bitmask is the VP which Cluster0 attached to. PD_ESMART is
	 * shared between Esmart1/2/3, it's bitmask will be all the VP
	 * which Esmart1/2/3 attached to.
	 * This is used to check if we can power off a PD by vsync.
	 */
	uint8_t vp_mask;

	const struct vop2_power_domain_data *data;
	struct list_head list;
	struct delayed_work power_off_work;
};

struct vop2_zpos {
	struct drm_plane *plane;
	int win_phys_id;
	int zpos;
};

union vop2_alpha_ctrl {
	uint32_t val;
	struct {
		/* [0:1] */
		uint32_t color_mode:1;
		uint32_t alpha_mode:1;
		/* [2:3] */
		uint32_t blend_mode:2;
		uint32_t alpha_cal_mode:1;
		/* [5:7] */
		uint32_t factor_mode:3;
		/* [8:9] */
		uint32_t alpha_en:1;
		uint32_t src_dst_swap:1;
		uint32_t reserved:6;
		/* [16:23] */
		uint32_t glb_alpha:8;
	} bits;
};

union vop2_bg_alpha_ctrl {
	uint32_t val;
	struct {
		/* [0:1] */
		uint32_t alpha_en:1;
		uint32_t alpha_mode:1;
		/* [2:3] */
		uint32_t alpha_pre_mul:1;
		uint32_t alpha_sat_mode:1;
		/* [4:7] */
		uint32_t reserved:4;
		/* [8:15] */
		uint32_t glb_alpha:8;
	} bits;
};

struct vop2_alpha {
	union vop2_alpha_ctrl src_color_ctrl;
	union vop2_alpha_ctrl dst_color_ctrl;
	union vop2_alpha_ctrl src_alpha_ctrl;
	union vop2_alpha_ctrl dst_alpha_ctrl;
};

struct vop2_alpha_config {
	bool src_premulti_en;
	bool dst_premulti_en;
	bool src_pixel_alpha_en;
	bool dst_pixel_alpha_en;
	u16 src_glb_alpha_value;
	u16 dst_glb_alpha_value;
};

struct vop2_plane_state {
	struct drm_plane_state base;
	int format;
	int zpos;
	struct drm_rect src;
	struct drm_rect dest;
	dma_addr_t yrgb_mst;
	dma_addr_t uv_mst;
	size_t fb_size;/* fb size */
	bool afbc_en;
	bool hdr_in;
	bool hdr2sdr_en;
	bool r2y_en;
	bool y2r_en;
	bool cgc_en;
	bool dci_en;
	uint32_t csc_mode;
	uint32_t hdr_type;
	struct post_csc_coef csc_coef;
	uint8_t xmirror_en;
	uint8_t ymirror_en;
	uint8_t rotate_90_en;
	uint8_t rotate_270_en;
	uint8_t afbc_half_block_en;
	uint8_t tiled_en;
	int eotf;
	int global_alpha;
	int blend_mode;
	uint32_t background;
	uint32_t alpha_map;
	uint64_t color_key;
	unsigned long offset;
	int pdaf_data_type;
	u8 dovi_input_type;
	bool async_commit;

	struct drm_property_blob *dci_data;
	struct drm_property_blob *msmart_data;
	struct drm_property_blob *ext_data;
};

/*
 * Software mirror of one CRC block (region config, key pool, counters),
 * shared by vop2_crc_config() and the IRQ handler under vop2->irq_lock.
 * Embedded in both struct vop2_win and struct vop2_video_port so each
 * source owns an independent state.
 */
struct vop2_crc_state {
	struct rockchip_crc_region regions[ROCKCHIP_CRC_REGION_NR];
	u32 key_values[ROCKCHIP_CRC_KEY_VALUE_NR];
	u32 key_tie;
	u32 key_value_en;
	u32 mismatch_cnt[ROCKCHIP_CRC_REGION_NR];
	u32 freeze_cnt[ROCKCHIP_CRC_REGION_NR];
	bool global_freeze_en;
	u32 freeze_num;
	u32 global_freeze_cnt;
};

/*
 * Resolved per-source CRC configuration pointers.  Filled by
 * vop2_crc_resolve_target() so that callers
 * don't need long parameter lists.
 */
struct vop2_crc_src {
	struct rockchip_crc_region *regions;
	u32 *key_values;
	u32 *key_tie;
	u32 *key_value_en;
	u32 *mismatch_cnt;
	u32 *freeze_cnt;
	u32 *freeze_num;
	u32 *global_freeze_cnt;
	bool *global_freeze_en;
};

struct vop2_win {
	const char *name;
	struct vop2 *vop2;
	struct vop2_win *parent;
	struct vop2_win *source_win;
	struct drm_plane base;

	/*
	 * This is for cluster window
	 *
	 * A cluster window can split as two windows:
	 * a main window and a sub window.
	 */
	bool two_win_mode;

	/**
	 * ---------------------------
	 * |          |              |
	 * | Left     |  Right       |
	 * |          |              |
	 * | Cluster0 |  Cluster1    |
	 * ---------------------------
	 */

	/*
	 * @splice_mode_right: As right part of the screen in splice mode.
	 */
	bool splice_mode_right;

	/**
	 * @splice_win: splice win which used to splice for a plane
	 * hdisplay > 4096
	 */
	struct vop2_win *splice_win;
	struct vop2_win *left_win;

	uint8_t splice_win_id;

	struct vop2_power_domain *pd;

	/**
	 * @phys_id: physical id for cluster0/1, esmart0/1, smart0/1
	 * Will be used as a identification for some register
	 * configuration such as OVL_LAYER_SEL/OVL_PORT_SEL.
	 */
	uint8_t phys_id;

	/**
	 * @win_id: graphic window id, a cluster maybe split into two
	 * graphics windows.
	 */
	uint8_t win_id;
	/**
	 * @area_id: multi display region id in a graphic window, they
	 * share the same win_id.
	 */
	uint8_t area_id;
	/**
	 * @plane_id: unique plane id.
	 */
	uint8_t plane_id;
	/**
	 * @layer_id: id of the layer which the window attached to
	 */
	uint8_t layer_id;
	const uint8_t *layer_sel_id;
	/**
	 * @vp_mask: Bitmask of video_port0/1/2 this win attached to,
	 * one win can only attach to one vp at the one time.
	 */
	uint8_t vp_mask;
	/**
	 * @old_vp_mask: Bitmask of video_port0/1/2 this win attached of last commit,
	 * this is used for trackng the change of VOP2_PORT_SEL register.
	 */
	uint8_t old_vp_mask;
	uint8_t zpos;
	uint32_t offset;
	uint8_t axi_id;
	uint8_t axi_yrgb_id;
	uint8_t axi_uv_id;
	uint8_t scale_engine_num;
	uint8_t possible_vp_mask;
	uint8_t reg_done_bit;
	enum drm_plane_type type;
	unsigned int max_upscale_factor;
	unsigned int max_downscale_factor;
	unsigned int supported_rotations;
	const uint8_t *dly;	/* hardware dly cycle */
	uint16_t dly_num;	/* calculated dly_num used to config register win_dly_num */
	/*
	 * vertical/horizontal scale up/down filter mode
	 */
	uint8_t hsu_filter_mode;
	uint8_t hsd_filter_mode;
	uint8_t vsu_filter_mode;
	uint8_t vsd_filter_mode;
	uint8_t hsd_pre_filter_mode;
	uint8_t vsd_pre_filter_mode;

	uint8_t csc_coe_bits;
	uint32_t csc_coe_offset;
	uint32_t dci_csc_coe_offset;

	/* capacity of msmart layer */
	uint32_t max_grids;
	uint32_t max_grids_per_row;
	uint32_t min_grids;

	struct vop_reg crc_enable;
	uint32_t crc_value_offset;
	const struct vop2_crc_regs *crc;

	const struct vop2_win_regs *regs;
	const uint64_t *format_modifiers;
	const uint32_t *formats;
	uint32_t nformats;
	uint64_t feature;
	struct drm_property *feature_prop;
	struct drm_property *input_width_prop;
	struct drm_property *input_height_prop;
	struct drm_property *output_width_prop;
	struct drm_property *output_height_prop;
	struct drm_property *color_key_prop;
	struct drm_property *scale_prop;
	struct drm_property *name_prop;
	struct drm_property *alpha_map_prop;
	/**
	 * @dci_data_prop: dci data interaction with userspace
	 */
	struct drm_property *dci_data_prop;
	/**
	 * @msmart_data_prop: msmart layer data interaction with userspace
	 */
	struct drm_property *msmart_data_prop;
	/**
	 * @dci_lut_gem_obj: gem obj to store dci lut
	 */
	struct rockchip_gem_object *dci_lut_gem_obj;

	uint32_t msmart_reg_cfg_count;
	/**
	 * @msmart_reg_gem_obj: gem obj to store msmart reg
	 */
	struct rockchip_gem_object *msmart_reg_gem_obj[2];
	/**
	 * @rk_plane_extend_data_prop: plane extend data interaction with userspace
	 */
	struct drm_property *rk_plane_extend_data_prop;

	/* per-plane CRC block region/key/mismatch/freeze config (independent per win) */
	struct vop2_crc_state crc_state;
};

struct vop2_cluster {
	bool splice_mode;
	struct vop2_win *main;
	struct vop2_win *sub;
};

struct vop2_layer {
	uint8_t id;
	/*
	 * @win_phys_id: window id of the layer selected.
	 * Every layer must make sure to select different
	 * windows of others.
	 */
	uint8_t win_phys_id;
	const struct vop2_layer_regs *regs;
};

struct vop2_wb_job {

	bool pending;
	/**
	 * @fs_vsync_cnt: frame start vysnc counter,
	 * used to get the write back complete event;
	 */
	uint32_t fs_vsync_cnt;
};

struct vop2_wb {
	uint8_t vp_id;
	struct drm_writeback_connector conn;
	const struct vop2_wb_regs *regs;
	struct vop2_wb_job jobs[VOP2_WB_JOB_MAX];
	uint8_t job_index;

	/**
	 * @job_lock:
	 *
	 * spinlock to protect the job between vop2_wb_commit and vop2_wb_handler in isr.
	 */
	spinlock_t job_lock;
	struct drm_property *wb_source_prop;
	uint64_t wb_source;
};

struct vop2_dovi_core {
	uint8_t id;
	struct vop2 *vop2;
	const struct vop2_dovi_regs *regs;
};

struct vop2_dsc {
	uint8_t id;
	uint8_t max_slice_num;
	uint8_t max_linebuf_depth;	/* used to generate the bitstream */
	uint8_t min_bits_per_pixel;	/* bit num after encoder compress */
	bool enabled;
	char attach_vp_id;
	const struct vop2_dsc_regs *regs;
	struct vop2_power_domain *pd;
};

enum vop2_wb_format {
	VOP2_WB_ARGB8888,
	VOP2_WB_RGB888,
	VOP2_WB_RGB565,
	VOP2_WB_YUV420SP = 4,
	VOP2_WB_INVALID = -1,
};

struct vop2_wb_connector_state {
	struct drm_connector_state base;
	dma_addr_t yrgb_addr;
	dma_addr_t uv_addr;
	enum vop2_wb_format format;
	struct vop2_win *wb_source_win;
	uint16_t scale_x_factor;
	uint8_t win_sel;
	uint8_t scale_x_en;
	uint8_t scale_y_en;
	uint8_t vp_id;
};

struct vop2_video_port {
	struct rockchip_crtc rockchip_crtc;
	struct rockchip_mcu_timing mcu_timing;
	struct vop2 *vop2;
	struct reset_control *dclk_rst;
	struct clk *dclk;
	struct clk *dclk_switch;
	struct clk *dclk_parent;
	struct dentry *debugfs;
	struct drm_info_list *debugfs_files;
	uint8_t id;
	bool layer_sel_update;
	bool xmirror_en;
	bool need_reset_p2i_flag;
	atomic_t post_buf_empty_flag;
	unsigned long dclk_max;
	struct vop_rect max_output;
	const struct vop2_video_port_regs *regs;

	struct completion dsp_hold_completion;
	struct completion line_flag_completion;

	/* protected by dev->event_lock */
	struct drm_pending_vblank_event *event;

	struct drm_flip_work fb_unref_work;
	unsigned long pending;

	struct pixel_shift_data pixel_shift;

	/**
	 * @hdr_in: Indicate we have a hdr plane input.
	 *
	 */
	bool hdr_in;
	/**
	 * @hdr_out: Indicate the screen want a hdr output
	 * from video port.
	 *
	 */
	bool hdr_out;
	/*
	 * @sdr2hdr_en: All the ui plane need to do sdr2hdr for a hdr_out enabled vp.
	 *
	 */
	bool sdr2hdr_en;
	/**
	 * @skip_vsync: skip on vsync when port_mux changed on this vp.
	 * a win move from one VP to another need wait one vsync until
	 * port_mut take effect before this win can be enabled.
	 *
	 */
	bool skip_vsync;
	/**
	 * @has_dci_enabled_win: Indicate dci enables on this vp.
	 * post csc input will be full range yuv.
	 *
	 */
	bool has_dci_enabled_win;

	/**
	 * @dclk_switch_enabled: a new refresh rate is config by userspace and the
	 * vrr type is switch dclk.
	 */
	bool dclk_switch_enabled;

	/**
	 * @bg_ovl_dly: The timing delay from background layer
	 * to overlay module.
	 */
	u8 bg_ovl_dly;

	/**
	 * @hdr_en: Set when has a hdr video input.
	 */
	int hdr_en;

	/**
	 * @cgc_en: Set when enable CGC module.
	 */
	int cgc_en;

	/**
	 * @dovi_hdr_mode: Set when use dovi.
	 */
	bool dovi_hdr_mode;
	/**
	 * @dovi_hdr_en: Set when dovi enabled.
	 */
	bool dovi_hdr_en;
	/**
	 * @dovi_hdr_in: Set when dovi input.
	 */
	bool dovi_hdr_in;

	/**
	 * @luma_avg_en: Set when luma avg statistics enabled.
	 */
	bool luma_avg_en;

	/**
	 * -----------------
	 * |      |       |
	 * | Left | Right |
	 * |      |       |
	 * | VP0  |  VP1  |
	 * -----------------
	 * @splice_mode_right: As right part of the screen in splice mode.
	 */
	bool splice_mode_right;

	/**
	 * @hdr10_at_splice_mode: enable hdr10 at splice mode on rk3588.
	 */
	bool hdr10_at_splice_mode;
	/**
	 * @left_vp: VP as left part of the screen in splice mode.
	 */
	struct vop2_video_port *left_vp;

	/**
	 * @win_mask: Bitmask of wins attached to the video port;
	 */
	uint32_t win_mask;
	/**
	 * @enabled_win_mask: Bitmask of enabled wins attached to the video port;
	 */
	uint32_t enabled_win_mask;

	/**
	 * @nr_layers: active layers attached to the video port;
	 */
	uint8_t nr_layers;

	int cursor_win_id;
	/**
	 * @output_if: output connector attached to the video port,
	 * this flag is maintained in vop driver, updated in crtc_atomic_enable,
	 * cleared in crtc_atomic_disable;
	 */
	u32 output_if;

	/**
	 * @active_tv_state: TV connector related states
	 */
	struct drm_tv_connector_state active_tv_state;

	/**
	 * @lut: store legacy gamma look up table
	 */
	u32 *lut;

	/**
	 * @gamma_lut_active: gamma states
	 */
	bool gamma_lut_active;

	/**
	 * @lut_dma_rid: lut dma id
	 */
	u16 lut_dma_rid;

	/**
	 * @gamma_lut: atomic gamma look up table
	 */
	struct drm_color_lut *gamma_lut;

	/**
	 * @cubic_lut_len: cubic look up table size
	 */
	u32 cubic_lut_len;

	/**
	 * @cubic_lut_gem_obj: gem obj to store cubic lut
	 */
	struct rockchip_gem_object *cubic_lut_gem_obj;

	/**
	 * @hdr_lut_gem_obj: gem obj to store hdr lut
	 */
	struct rockchip_gem_object *hdr_lut_gem_obj;

	/**
	 * @dovi_lut_gem_obj: gem obj to store dovi lut
	 */
	struct rockchip_gem_object *dovi_lut_gem_obj;

	/**
	 * @hdr_dynamic_metadata_gem_obj: gem obj to store dynamic metadata
	 */
	struct rockchip_gem_object *hdr_dynamic_metadata_gem_obj;

	/**
	 * @cubic_lut: cubic look up table
	 */
	struct drm_color_lut *cubic_lut;

	/**
	 * @loader_protect: loader logo protect state
	 */
	bool loader_protect;

	/**
	 * @dclk_div: dclk div = pixel_clock / dclk_request_from_pll
	 */
	u8 dclk_div;

	/**
	 * @sharp_disabled: Sharp is mutually exclusive with post-scaler and split,
	 * we configure whether sharp is disabled in dts
	 */
	bool sharp_disabled;

	/**
	 * @bypass_mode: help ensure the output data is consistent with the input data.
	 * The features acm/cgc/dci/dither/dovi/hdr/overscan/post csc/sharp that may change
	 * the raw data will be disabled.
	 *
	 * Only the plane csc is retained to ensure the basic display function works well.
	 * Therefore, in order to achieve complete consistency of input and output data, the
	 * userspace needs to make the color encoding and color range of plane consistent with
	 * those of connector.
	 */
	bool bypass_mode;

	/**
	 * @plane_mask: show the plane attach to this vp,
	 * it maybe init at dts file or uboot driver
	 */
	uint32_t plane_mask;

	/**
	 * @plane_mask_prop: plane mask interaction with userspace
	 */
	struct drm_property *plane_mask_prop;
	/**
	 * @reserved_plane_mask_prop: reserved plane mask interaction with userspace
	 */
	struct drm_property *reserved_plane_mask_prop;

	/**
	 * @feature_prop: crtc feature interaction with userspace
	 */
	struct drm_property *feature_prop;

	/**
	 * @variable_refresh_rate_prop: crtc variable refresh rate interaction with userspace
	 */
	struct drm_property *variable_refresh_rate_prop;

	/**
	 * @max_refresh_rate_prop: crtc max refresh rate interaction with userspace
	 */
	struct drm_property *max_refresh_rate_prop;

	/**
	 * @min_refresh_rate_prop: crtc min refresh rate interaction with userspace
	 */
	struct drm_property *min_refresh_rate_prop;

	/**
	 * @hdr_ext_data_prop: hdr extend data interaction with userspace
	 */
	struct drm_property *hdr_ext_data_prop;

	int hdrvivid_mode;

	/**
	 * @acm_lut_data_prop: acm lut data interaction with userspace
	 */
	struct drm_property *acm_lut_data_prop;
	/**
	 * @post_csc_data_prop: post csc data interaction with userspace
	 */
	struct drm_property *post_csc_data_prop;
	/**
	 * @post_sharp_data_prop: post sharp data interaction with userspace
	 */
	struct drm_property *post_sharp_data_prop;
	/**
	 * @output_width_prop: vp max output width prop
	 */
	struct drm_property *output_width_prop;
	/**
	 * @output_dclk_prop: vp max output dclk prop
	 */
	struct drm_property *output_dclk_prop;
	/**
	 * @luma_avg_prop: vp luma avg data and control prop
	 */
	struct drm_property *luma_avg_prop;

	/**
	 * @primary_plane_phy_id: vp primary plane phy id, the primary plane
	 * will be used to show uboot logo and kernel logo
	 */
	int primary_plane_phy_id;

	/**
	 * @reserved_plane_phy_id: reserved plane is used by third party OS,
	 * reserved plane is always on the top of overlay.
	 */
	int reserved_plane_phy_id;

	struct post_acm acm_info;
	struct post_csc csc_info;

	/**
	 * @refresh_rate_change: indicate whether refresh rate change
	 */
	bool refresh_rate_change;

	/**
	 * @acm_state_changed: indicate whether acm state change
	 */
	bool acm_state_changed;

	/**
	 * @has_extra_layer: like rk3576, the vp1 layer can merge into vp0 layer after overlay
	 */
	bool has_extra_layer;

	/**
	 * @has_scale_down_layer: use layer for scale down
	 */
	bool has_scale_down_layer;

	/**
	 * @crc_frame_num: calc crc frame num
	 */
	u32 crc_frame_num;

	/**
	 * @irq: independent irq for each vp
	 */
	int irq;

	/**
	 * @win_cfg_done_bits: control reg done bit for each win
	 */
	u32 win_cfg_done_bits;

	struct vop2_win *crc_source_win;

	/*
	 * @crc_target_win: window selected through crc/control but not yet
	 * activated by a crc/data open.  Latched by
	 * vop2_crc_set_target_win() (called from the debugfs layer after
	 * snapshotting crc->source under crc->lock) so that region/key config
	 * written before activation targets the right block without reading
	 * crtc->crc.source from irq_lock context, which cannot take
	 * crc->lock.
	 */
	struct vop2_win *crc_target_win;

	/* CRTC CRC block config (independent from each plane's own config) */
	struct vop2_crc_state crc_state;

	/*
	 * @crc_active: register descriptor of the CRC block currently
	 * serviced by this VP (NULL = none).  Points at the CRTC block
	 * (vp->regs->crc) or at the selected plane's block
	 * (crc_source_win->crc).  The software config/counters it pairs
	 * with are resolved via vop2_crc_resolve_target().
	 */
	const struct vop2_crc_regs *crc_active;

	/*
	 * @vop_enabled: guarded by vop2->irq_lock.  True while this VP's
	 * VOP registers are accessible: set by vop2_crtc_atomic_enable()
	 * once vop2_initial() has taken the runtime PM reference, cleared
	 * by vop2_crtc_atomic_disable() after quiescing the CRC block and
	 * before vop2_disable() powers the VOP off.  Debugfs writers read
	 * crtc->state->active without any lock shared with the disable
	 * path (which does not hold irq_lock either), so this flag is what
	 * stops vop2_crc_config()/vop2_crc_disable() from touching the
	 * registers of an unpowered VOP.
	 */
	bool vop_enabled;

	/*
	 * @crc_encoder_source: the active CRC source is the encoder (DP
	 * sink) CRC: its 3-word entries are added over AUX by
	 * drm_dp_aux_crc_work, so get_crc() must skip the VOP readout —
	 * the legacy single-u32 readout would under-fill the entry and
	 * leak stack data into crc/data.  Latched under irq_lock by
	 * vop2_crtc_set_crc_source(); sampled with READ_ONCE like
	 * crc_source_win above.
	 */
	bool crc_encoder_source;
};

struct vop2_extend_pll {
	struct list_head list;
	struct clk *clk;
	char clk_name[32];
	u32 vp_mask;
};

struct vop2_resource {
	struct resource *res;
	void __iomem *regs;
};

struct vop2_shared_mode_res {
	uint32_t shared_mode;
	uint32_t vp_mask;
	uint32_t plane_mask;
	uint32_t axi_id;
};

struct vop2_err_event {
	u64 count;
	unsigned long begin;
};

struct vop2 {
	u32 version;
	struct device *dev;
	struct drm_device *drm_dev;
	struct vop2_dovi_core dovi_cores[ROCKCHIP_MAX_DOVI_CORE];
	struct vop2_dsc dscs[ROCKCHIP_MAX_CRTC];
	struct vop2_video_port vps[ROCKCHIP_MAX_CRTC];
	struct vop2_wb wb;
	struct drm_prop_enum_list *plane_name_list;
	struct vop2_shared_mode_res shared_mode_res;
	bool is_iommu_enabled;
	bool is_enabled;
	bool support_multi_area;
	bool disable_afbc_win;

	/* no move win from one vp to another */
	bool disable_win_move;
	/*
	 * Usually we increase old fb refcount at
	 * atomic_flush and decrease it when next
	 * vsync come, this can make user the fb
	 * not been releasced before vop finish use
	 * it.
	 *
	 * But vop decrease fb refcount by a thread
	 * vop2_unref_fb_work, which may run a little
	 * slow sometimes, so when userspace do a rmfb,
	 *
	 * see drm_mode_rmfb,
	 * it will find the fb refcount is still > 1,
	 * than goto a fallback to init drm_mode_rmfb_work_fn,
	 * this will cost a long time(>10 ms maybe) and block
	 * rmfb work. Some userspace don't have with this(such as vo).
	 *
	 * Don't reference framebuffer refcount by
	 * drm_framebuffer_get as some userspace want
	 * rmfb as soon as possible(nvr vo). And the userspace
	 * should make sure release fb after it receive the vsync.
	 */
	bool skip_ref_fb;

	/*
	 * report iommu fault event to userspace
	 */
	bool report_iommu_fault;

	/*
	 * report post buf empty error event to userspace
	 */
	bool report_post_buf_empty;

	/* disable vop writeback */
	bool disable_wb;

	/*
	 * The extend phy pll shared mode is only used when extend phy pll
	 * enabled. When extend phy pll shared mode is true, it mean that
	 * a hdmi phy pll that is in use can be take over by a subsequently
	 * connected interface. Otherwise, The hdmi phy pll can be only used
	 * by the vp that attach this hdmi itself.
	 */
	bool extend_phy_pll_shared_mode;

	bool loader_protect;

	bool aclk_rate_reset;

	bool merge_irq;

	bool iommu_fault_in_progress;

	/**
	 * @cluster_once_enabled:
	 * RK3572 Cluster0 and Cluster1 share one AFBC decoder.
	 * Cluster1 with AFBC must not be enabled before Cluster0's first enable.
	 * This flag tracks whether Cluster0 has ever been enabled since VOP power-on,
	 * so the restriction can be relaxed after the first enable sequence.
	 *
	 * Reset on VOP disable for correctness across suspend/resume.
	 */
	bool cluster_once_enabled;

	/**
	 * @sync_vp_masks: Array of the video port group bitmasks with the
	 * display synchronization function;
	 *
	 * A group of VPs can only be synchronized after all the members of
	 * it are active. Among the fully active groups that contain the VP
	 * just enabled, the one with the most VPs is synchronized.
	 */
	u8 sync_vp_masks[VOP2_MAX_SYNC_GROUPS];
	/**
	 * @num_sync_vp_masks: Number of the valid entries in sync_vp_masks;
	 */
	u8 num_sync_vp_masks;

	/* Mask to disable AFBC support per window */
	u32 disable_afbc_mask;

	unsigned long aclk_current_freq;
	enum rockchip_drm_vop_aclk_mode aclk_mode;

	const struct vop2_data *data;
	/* Number of win that registered as plane,
	 * maybe less than the total number of hardware
	 * win.
	 */
	uint32_t registered_num_wins;
	uint8_t used_mixers;
	uint8_t esmart_lb_mode;
	/**
	 * @active_vp_mask: Bitmask of active video ports;
	 */
	uint8_t active_vp_mask;
	/**
	 * @active_display_mask: Bitmask of active display;
	 */
	uint8_t active_display_mask;

	uint16_t port_mux_cfg;

	uint32_t *regsbak;
	struct regmap *grf;
	struct regmap *sys_grf;
	struct regmap *vo1_grf;
	struct regmap *sys_pmu;
	struct regmap *ioc_grf;

	/* physical map length of vop2 register */
	uint32_t len;

	/* one time only one process allowed to config the register */
	spinlock_t reg_lock;
	/* lock vop2 irq reg */
	spinlock_t irq_lock;
	/* protects crtc enable/disable */
	struct mutex vop2_lock;
	struct vop2_resource base_res;
	struct vop2_resource lut_res;
	struct vop2_resource acm_res;
	struct vop2_resource sharp_res;

	int irq;

	int virtual_irq;

	/*
	 * Some globle resource are shared between all
	 * the vidoe ports(crtcs), so we need a ref counter here.
	 */
	unsigned int enable_count;
	struct clk *hclk;
	struct clk *aclk;
	struct clk *pclk;
	struct clk *aclk_dovi;
	struct clk *aclk_div2_src;
	struct clk *aclk_root;
	struct reset_control *ahb_rst;
	struct reset_control *axi_rst;
	struct csu_clk *csu_aclk;

	/* list_head of extend clk */
	struct list_head extend_clk_list_head;
	/* list_head of internal clk */
	struct list_head clk_list_head;
	struct list_head pd_list_head;
	struct work_struct post_buf_empty_work;
	struct workqueue_struct *workqueue;

	struct vop2_layer layers[ROCKCHIP_MAX_LAYER];

#ifdef CONFIG_PM_DEVFREQ
	struct rockchip_opp_info opp_info;
	struct devfreq *devfreq;
	struct monitor_dev_info *mdev_info;
	struct opp_table *opp_table;
	unsigned long aclk_target_freq;
	u32 aclk_mode_rate[ROCKCHIP_VOP_ACLK_MAX_MODE];
#endif
	struct vop2_err_event post_buf_empty;

	/* aclk auto cs div */
	u32 csu_div;
	/* aclk auto cs threshold */
	u32 csu_threshold;
	/* must put at the end of the struct */
	struct vop2_win win[];
};

struct vop2_clk {
	struct vop2 *vop2;
	struct list_head list;
	unsigned long rate;
	struct clk_hw hw;
	struct clk_divider div;
	int div_val;
	u8 parent_index;
};

struct msmart_grid_scan_point {
	int point_y;
	int delta;
};

#define to_vop2_clk(_hw) container_of(_hw, struct vop2_clk, hw)

/*
 * bus-format types.
 */
struct drm_bus_format_enum_list {
	int type;
	const char *name;
};

static const struct drm_bus_format_enum_list drm_bus_format_enum_list[] = {
	{ DRM_MODE_CONNECTOR_Unknown, "Unknown" },
	{ MEDIA_BUS_FMT_RGB565_1X16, "RGB565_1X16" },
	{ MEDIA_BUS_FMT_RGB666_1X18, "RGB666_1X18" },
	{ MEDIA_BUS_FMT_RGB666_1X24_CPADHI, "RGB666_1X24_CPADHI" },
	{ MEDIA_BUS_FMT_RGB666_1X7X3_SPWG, "RGB666_1X7X3_SPWG" },
	{ MEDIA_BUS_FMT_YUV8_1X24, "YUV8_1X24" },
	{ MEDIA_BUS_FMT_UYYVYY8_0_5X24, "UYYVYY8_0_5X24" },
	{ MEDIA_BUS_FMT_YUV10_1X30, "YUV10_1X30" },
	{ MEDIA_BUS_FMT_UYYVYY10_0_5X30, "UYYVYY10_0_5X30" },
	{ MEDIA_BUS_FMT_RGB565_2X8_LE, "RGB565_2X8_LE" },
	{ MEDIA_BUS_FMT_RGB888_3X8, "RGB888_3X8" },
	{ MEDIA_BUS_FMT_RGB888_DUMMY_4X8, "RGB888_DUMMY_4X8" },
	{ MEDIA_BUS_FMT_RGB888_1X24, "RGB888_1X24" },
	{ MEDIA_BUS_FMT_RGB888_1X7X4_SPWG, "RGB888_1X7X4_SPWG" },
	{ MEDIA_BUS_FMT_RGB888_1X7X4_JEIDA, "RGB888_1X7X4_JEIDA" },
	{ MEDIA_BUS_FMT_UYVY8_2X8, "UYVY8_2X8" },
	{ MEDIA_BUS_FMT_YUYV8_1X16, "YUYV8_1X16" },
	{ MEDIA_BUS_FMT_UYVY8_1X16, "UYVY8_1X16" },
	{ MEDIA_BUS_FMT_RGB101010_1X30, "RGB101010_1X30" },
	{ MEDIA_BUS_FMT_YUYV10_1X20, "YUYV10_1X20" },
};

static DRM_ENUM_NAME_FN(drm_get_bus_format_name, drm_bus_format_enum_list)

static inline void rk3588_vop2_dsc_cfg_done(struct drm_crtc *crtc);
static inline void vop2_cfg_done(struct drm_crtc *crtc);
static void vop2_wait_for_fs_by_done_bit_status(struct vop2_video_port *vp);
static int vop2_clk_reset(struct reset_control *rstc);
static inline bool vop2_cluster_window(struct vop2_win *win);
static inline bool vop2_cluster_sub_window(struct vop2_win *win);
static inline bool vop2_multi_area_window(struct vop2_win *win);
static inline bool vop2_multi_area_sub_window(struct vop2_win *win);
static void vop2_wait_for_scan_timing_max_to_assigned_line(struct vop2_video_port *vp,
							   u32 current_line,
							   u32 wait_line);
static void vop2_wait_for_scan_timing_from_the_assigned_line(struct vop2_video_port *vp,
							     u32 current_line,
							     u32 wait_line);

static inline struct vop2_video_port *to_vop2_video_port(struct drm_crtc *crtc)
{
	struct rockchip_crtc *rockchip_crtc;

	rockchip_crtc = container_of(crtc, struct rockchip_crtc, crtc);

	return container_of(rockchip_crtc, struct vop2_video_port, rockchip_crtc);
}

static void vop2_lock(struct vop2 *vop2)
{
	mutex_lock(&vop2->vop2_lock);
	rockchip_dmcfreq_lock();
}

static void vop2_unlock(struct vop2 *vop2)
{
	rockchip_dmcfreq_unlock();
	mutex_unlock(&vop2->vop2_lock);
}

static inline void vop2_grf_writel(struct regmap *regmap, struct vop_reg reg, u32 v)
{
	u32 val = 0;

	if (IS_ERR_OR_NULL(regmap))
		return;

	if (reg.mask) {
		val = (v << reg.shift) | (reg.mask << (reg.shift + 16));
		regmap_write(regmap, reg.offset, val);
	}
}

static inline uint32_t vop2_grf_readl(struct regmap *regmap, const struct vop_reg *reg)
{
	uint32_t v;

	regmap_read(regmap, reg->offset, &v);

	return v;
}

static inline void vop2_writel(struct vop2 *vop2, uint32_t offset, uint32_t v)
{
	writel(v, vop2->base_res.regs + offset);
	vop2->regsbak[offset >> 2] = v;
}

static inline uint32_t vop2_readl(struct vop2 *vop2, uint32_t offset)
{
	return readl(vop2->base_res.regs + offset);
}

static inline uint32_t vop2_read_reg(struct vop2 *vop2, uint32_t base,
				     const struct vop_reg *reg)
{
	return (vop2_readl(vop2, base + reg->offset) >> reg->shift) & reg->mask;
}

static inline uint32_t vop2_read_reg_bak(struct vop2 *vop2, uint32_t base,
					 const struct vop_reg *reg)
{
	return (vop2->regsbak[(base + reg->offset) >> 2] >> reg->shift) & reg->mask;
}

static inline uint32_t vop2_read_grf_reg(struct regmap *regmap, const struct vop_reg *reg)
{
	return (vop2_grf_readl(regmap, reg) >> reg->shift) & reg->mask;
}

static inline void vop2_write_reg_uncached(struct vop2 *vop2, const struct vop_reg *reg, uint32_t v)
{
	uint32_t offset = reg->offset;
	uint32_t cached_val = vop2->regsbak[offset >> 2];

	if (!reg->mask)
		return;

	v = (cached_val & ~(reg->mask << reg->shift)) | ((v & reg->mask) << reg->shift);
	writel(v, vop2->base_res.regs + offset);
}

static void vop2_mask_write(struct vop2 *vop2, uint32_t offset,
			    uint32_t mask, uint32_t shift, uint32_t v,
			    bool write_mask, bool relaxed)
{
	uint32_t cached_val;

	if (!mask || !vop2 || !vop2->base_res.regs)
		return;

	if (write_mask) {
		/*
		 * Hiword-write encodes the write-enable mask in bits [31:16], so
		 * the data field must fit entirely within bits [15:0]. A field
		 * beyond bit 15 (e.g. at bit 31) cannot be updated this way and
		 * silently corrupts adjacent bits; bail out instead.
		 */
		if (WARN_ON_ONCE((mask << shift) & GENMASK(31, 16))) {
			drm_err_ratelimited(vop2->drm_dev,
					    "bad hiword field: off=0x%x mask=0x%x shift=%u\n",
					    offset, mask, shift);
			return;
		}
		v = ((v & mask) << shift) | (mask << (shift + 16));
	} else {
		if (!vop2->regsbak)
			return;

		cached_val = vop2->regsbak[offset >> 2];

		v = (cached_val & ~(mask << shift)) | ((v & mask) << shift);
		vop2->regsbak[offset >> 2] = v;
	}

	if (relaxed)
		writel_relaxed(v, vop2->base_res.regs + offset);
	else
		writel(v, vop2->base_res.regs + offset);
}

static inline u32 vop2_line_to_time(struct drm_display_mode *mode, int line)
{
	u64 val = 1000000000ULL * mode->crtc_htotal * line;

	do_div(val, mode->crtc_clock);
	do_div(val, 1000000);

	return val; /* us */
}

static inline bool vop2_plane_active(struct drm_plane_state *pstate)
{
	if (!pstate || !pstate->fb)
		return false;
	else
		return true;
}

static inline bool is_vop3(struct vop2 *vop2)
{
	if (vop2->version == VOP_VERSION_RK3568 || vop2->version == VOP_VERSION_RK3588)
		return false;
	else
		return true;
}

static inline bool is_used_axi(struct vop2 *vop2, uint32_t axi_id)
{
	if (!vop2->shared_mode_res.shared_mode)
		return true;

	if (vop2->shared_mode_res.axi_id == axi_id)
		return true;
	else
		return false;
}

static bool is_extra_layer(struct vop2 *vop2, struct vop2_win *win)
{
	switch (vop2->version) {
	case VOP_VERSION_RK3576:
		if (win->phys_id == ROCKCHIP_VOP2_ESMART1 ||
		    win->phys_id == ROCKCHIP_VOP2_ESMART3)
			return true;
		else
			return false;
	case VOP_VERSION_RK3572:
		if (win->phys_id == ROCKCHIP_VOP2_ESMART1 ||
		    win->phys_id == ROCKCHIP_VOP2_MSMART1)
			return true;
		else
			return false;
	default:
		return false;
	}
}

static inline bool vop2_is_dovi_mode(struct vop2_video_port *vp)
{
	return vp->dovi_hdr_mode;
}

static bool vop2_soc_is_rk3566(void)
{
	return soc_is_rk3566();
}

static bool vop2_is_mirror_win(struct vop2_win *win)
{
	return soc_is_rk3566() && (win->feature & WIN_FEATURE_MIRROR);
}

static bool vop2_win_can_attach_to_vp(struct vop2_video_port *vp, struct vop2_win *win)
{
	return win->possible_vp_mask & BIT(vp->id);
}

static uint64_t vop2_soc_id_fixup(uint64_t soc_id)
{
	switch (soc_id) {
	case 0x3566:
		if (rockchip_get_cpu_version())
			return 0x3566A;
		else
			return 0x3566;
	case 0x3568:
		if (rockchip_get_cpu_version())
			return 0x3568A;
		else
			return 0x3568;
	default:
		return soc_id;
	}
}

static void vop2_crtc_standby(struct drm_crtc *crtc, bool standby)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;

	if (standby) {
		VOP_MODULE_SET(vop2, vp, standby, 1);
		mdelay(20);
	} else {
		VOP_MODULE_SET(vop2, vp, standby, 0);
	}
}

static bool vop2_wait_vps_standby(struct vop2 *vop2, unsigned long crtc_mask)
{
	struct vop2_video_port *vp;
	int vp_id;

	/*
	 * The edpi_wms_fs reg can help check whether the VP is in standby
	 * state: 1 is in standby while 0 is not.
	 */
	for_each_set_bit(vp_id, &crtc_mask, ROCKCHIP_MAX_CRTC) {
		vp = &vop2->vps[vp_id];
		if (!VOP_MODULE_GET(vop2, vp, edpi_wms_fs))
			return false;
	}

	return true;
}

static int vop2_crtc_sync(struct drm_crtc *crtc, unsigned long crtc_mask)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct drm_crtc_state *state;
	bool status;
	unsigned long flags;
	u32 timeout_ms = 0;
	int vp_id;
	int ret;

	/* It it not allowed to operate on a vp which is not active yet */
	crtc_mask &= vop2->active_vp_mask;
	if (!crtc_mask)
		return 0;

	dev_dbg(vop2->dev, "Sync crtc_mask: 0x%lx\n", crtc_mask);

	for_each_set_bit(vp_id, &crtc_mask, ROCKCHIP_MAX_CRTC) {
		vp = &vop2->vps[vp_id];
		VOP_MODULE_SET(vop2, vp, standby, 1);

		state = vp->rockchip_crtc.crtc.state;
		timeout_ms += DIV_ROUND_UP(1000, drm_mode_vrefresh(&state->adjusted_mode));
	}

	ret = read_poll_timeout_atomic(vop2_wait_vps_standby, status, status,
				       VOP2_READ_POLL_DELAY_US,
				       timeout_ms * 1000 * 3 / 2, false,
				       vop2, crtc_mask);
	if (ret)
		dev_err(vop2->dev, "Wait vps standby timeout, crtc_mask: 0x%lx\n", crtc_mask);

	local_irq_save(flags);

	for_each_set_bit(vp_id, &crtc_mask, ROCKCHIP_MAX_CRTC) {
		vp = &vop2->vps[vp_id];
		VOP_MODULE_SET(vop2, vp, standby, 0);
	}

	local_irq_restore(flags);

	return ret;
}

static void vop2_crtc_sync_vps(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	u8 sync_mask = 0, mask;
	int i;

	/*
	 * A group of VPs can only be synchronized after all the members of it
	 * are active, and the synchronization is only triggered by the VP that
	 * belongs to a fully active group. Among the fully active groups that
	 * contain the VP just enabled, the one with the most VPs, which is
	 * also the first one listed on a tie, is synchronized, so that a
	 * re-enabled member of a larger group resynchronizes the whole group
	 * rather than a subgroup of it.
	 */
	for (i = 0; i < vop2->num_sync_vp_masks; i++) {
		mask = vop2->sync_vp_masks[i];

		if (!(mask & BIT(vp->id)))
			continue;

		if ((vop2->active_vp_mask & mask) != mask)
			continue;

		if (hweight8(mask) > hweight8(sync_mask))
			sync_mask = mask;
	}

	if (!sync_mask)
		return;

	vop2_crtc_sync(crtc, sync_mask);
}

static void vop2_crtc_output_post_enable(struct drm_crtc *crtc, int intf)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);

	if (intf & VOP_OUTPUT_IF_DP0)
		VOP_CTRL_SET(vop2, dp0_en, 1);
	else if (intf & VOP_OUTPUT_IF_DP1)
		VOP_CTRL_SET(vop2, dp1_en, 1);
	else if (intf & VOP_OUTPUT_IF_DP2)
		VOP_CTRL_SET(vop2, dp2_en, 1);

	if (output_if_is_dp(intf)) {
		vop2_cfg_done(crtc);
		vop2_wait_for_fs_by_done_bit_status(vp);
	}

	if (!vp->loader_protect)
		vop2_clk_reset(vp->dclk_rst);

	vop2_crtc_sync_vps(crtc);

	/*
	 * DSC has strict constraint with timing output from VOP.
	 * If vp reset dclk after DSC ready, something will be
	 * wrong with DSC. To avoid this issue, it need set dsc
	 * config done after dclk reset.
	 */
	if (vcstate->dsc_enable)
		rk3588_vop2_dsc_cfg_done(crtc);

	drm_info(vop2, "vp%d post enable for intf:%x\n", vp->id, intf);
}

static void vop2_crtc_output_pre_disable(struct drm_crtc *crtc, int intf)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;

	if (intf & VOP_OUTPUT_IF_DP0)
		VOP_CTRL_SET(vop2, dp0_en, 0);
	else if (intf & VOP_OUTPUT_IF_DP1)
		VOP_CTRL_SET(vop2, dp1_en, 0);
	else if (intf & VOP_OUTPUT_IF_DP2)
		VOP_CTRL_SET(vop2, dp2_en, 0);

	if (output_if_is_dp(intf)) {
		vop2_cfg_done(crtc);
		vop2_wait_for_fs_by_done_bit_status(vp);
	}

	drm_info(vop2, "vop disable intf:%x\n", intf);
}

static inline const struct vop2_win_regs *vop2_get_win_regs(struct vop2_win *win,
							    const struct vop_reg *reg)
{
	if (!reg->mask && win->parent)
		return win->parent->regs;

	return win->regs;
}

static inline uint32_t vop2_get_intr_type(struct vop2 *vop2, const struct vop_intr *intr,
					  const struct vop_reg *reg, int type)
{
	uint32_t val, i;
	uint32_t ret = 0;

	val = vop2_read_reg(vop2, 0, reg);

	for (i = 0; i < intr->nintrs; i++) {
		if ((type & intr->intrs[i]) && (val & 1 << i))
			ret |= intr->intrs[i];
	}

	return ret;
}

static struct vop2_win *vop2_find_win_by_name(struct vop2 *vop2, const char *name)
{
	struct vop2_win *win;
	int i;

	for (i = 0; i < vop2->registered_num_wins; i++) {
		win = &vop2->win[i];
		if (!strcmp(win->name, name))
			return win;
	}

	return NULL;
}

/*
 * Resolve the arrays that region/key configuration should target: the
 * active source's arrays (crc_source_win set), otherwise the source
 * selected via crc/control but not yet activated (crc_target_win).
 * Falls back to CRTC arrays when no plane is selected.
 *
 * crtc->crc.source must not be read here: the DRM core replaces and
 * frees it under crtc->crc.lock (a control write racing a crc/data
 * close can kfree the string while this runs under irq_lock), so the
 * resolution is latched in crc_target_win by the debugfs layer's
 * resolve_target() callback instead.
 */
static void vop2_crc_resolve_target(struct vop2_video_port *vp,
				    struct vop2_crc_src *s)
{
	struct vop2_win *win = vp->crc_source_win ?: vp->crc_target_win;

	if (win) {
		s->regions = win->crc_state.regions;
		s->key_values = win->crc_state.key_values;
		s->key_tie = &win->crc_state.key_tie;
		s->key_value_en = &win->crc_state.key_value_en;
		s->mismatch_cnt = win->crc_state.mismatch_cnt;
		s->freeze_cnt = win->crc_state.freeze_cnt;
		s->freeze_num = &win->crc_state.freeze_num;
		s->global_freeze_en = &win->crc_state.global_freeze_en;
		s->global_freeze_cnt = &win->crc_state.global_freeze_cnt;
		return;
	}

	s->regions = vp->crc_state.regions;
	s->key_values = vp->crc_state.key_values;
	s->key_tie = &vp->crc_state.key_tie;
	s->key_value_en = &vp->crc_state.key_value_en;
	s->mismatch_cnt = vp->crc_state.mismatch_cnt;
	s->freeze_cnt = vp->crc_state.freeze_cnt;
	s->freeze_num = &vp->crc_state.freeze_num;
	s->global_freeze_en = &vp->crc_state.global_freeze_en;
	s->global_freeze_cnt = &vp->crc_state.global_freeze_cnt;
}

/*
 * Build the per-region enable mask (bit i = region i) from the
 * user-configured regions.
 */
static u32 vop2_crc_region_mask(struct rockchip_crc_region *regions, int nr)
{
	u32 mask = 0;
	int i;

	for (i = 0; i < nr; i++)
		if (regions[i].enable)
			mask |= BIT(i);

	return mask;
}

/* per-region interrupt status/enable bit positions inside one CRC block */
static u32 vop2_crc_err_bit(const struct vop2_crc_regs *crc, int i)
{
	return BIT(i * crc->irq_stride + crc->err_bit_off);
}

static u32 vop2_crc_freeze_bit(const struct vop2_crc_regs *crc, int i)
{
	return BIT(i * crc->irq_stride + crc->freeze_bit_off);
}

/*
 * INT_CLR is write-1-to-clear and carries no write_mask (unlike INT_EN),
 * so the field bits must be shifted into place by hand; @bits comes from
 * INT_STATUS (same layout) or int_clr.mask to clear everything.
 */
static void vop2_crc_int_clr(struct vop2 *vop2,
			     const struct vop2_crc_regs *crc, u32 bits)
{
	vop2_writel(vop2, crc->int_clr.offset,
		    (bits & crc->int_clr.mask) << crc->int_clr.shift);
}

/*
 * The per-region interrupt bits are computed as BIT(i * irq_stride + off)
 * and combined into a u32, and global_freeze_bit is used as BIT() too:
 * every bit of a block must stay below 32.  A larger value would silently
 * truncate to unrelated bits on 64-bit (and is UB in BIT() on 32-bit).
 */
static bool vop2_crc_irq_bits_valid(const struct vop2_crc_regs *crc, int nr)
{
	unsigned int max_off = max(crc->err_bit_off, crc->freeze_bit_off);

	if ((nr - 1) * crc->irq_stride + max_off >= 32)
		return false;

	return crc->global_freeze_bit < 32;
}

/*
 * Convert an ARGB8888 key value to the VOP CRC expanded word format:
 * (R<<22)|(G<<12)|(B<<2), matching how pixels are fed into the CRC engine.
 */
static u32 vop2_crc_key_argb_to_expand(u32 argb)
{
	u8 r = (argb >> 16) & 0xff;
	u8 g = (argb >> 8) & 0xff;
	u8 b = argb & 0xff;

	return (r << 22) | (g << 12) | (b << 2);
}

/*
 * Read the per-frame CRC values of one block into @crcs:
 * crcs[0] = global (always on), crcs[1..N] = region0..N-1.
 */
static void vop2_crc_read_frame_values(struct vop2 *vop2,
				       const struct vop2_crc_regs *crc,
				       u32 crcs[1 + ROCKCHIP_CRC_REGION_NR])
{
	int i;

	crcs[0] = vop2_readl(vop2, crc->global_value.offset);
	for (i = 0; i < vop2->data->crc_region_nr; i++)
		crcs[1 + i] = vop2_readl(vop2, crc->region_value[i].offset);
}

/*
 * Config the CRC block of the currently selected source.  Resolves the
 * per-source region/key/freeze arrays via vop2_crc_resolve_target(), then
 * writes KEY_VALUE, KEY_TIE, COORD, expected values, FREEZE_NUM, INT_EN
 * and CRC_CTRL fields for all enabled regions.  Also enables global full-
 * screen CRC (bit30) so the global value is always available.
 *
 * Concurrency: shared CRC state (config arrays, counters) is protected by
 * vop2->irq_lock.  It is held here across the register programming (the
 * writes go through vop2_mask_write RMW, and the IRQ handler holds the
 * same lock while servicing a block) and by every writer that updates the
 * arrays.  vop2_cfg_done() and vop2_wait_for_fs_by_done_bit_status() must
 * stay outside the lock: the RK3568 cfg_done path
 * (rk3568_vop2_cfg_done -> vop2_pending_done_bits) busy-waits for a frame
 * start via readx_poll_timeout_atomic for up to 100 ms, which must not
 * run in an irqsave section with irq_lock held.  Because of that wait the
 * function takes the lock twice, in two critical sections around the
 * frame-start wait: the second one must re-sample crc_active/vop_enabled,
 * which set_crc_source()/atomic_disable() may have changed in between.
 */
static void vop2_crc_config(struct vop2_video_port *vp)
{
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_crc_regs *crc, *crc_first;
	struct vop2_crc_src s;
	u32 int_en = 0;
	u32 key_en = 0;
	u32 key_mode = 0;
	u32 err_en = 0;
	u32 freeze_en = 0;
	bool has_color_key = false;
	unsigned long flags;
	int i;

	if (!vop2->data->crc_region_nr)
		return;

	spin_lock_irqsave(&vop2->irq_lock, flags);

	/*
	 * Sample the block under the lock: set_crc_source detaches it here.
	 * vop_enabled must be checked under the same lock: it is cleared by
	 * atomic_disable() before vop2_disable() drops the runtime PM
	 * reference, and the callers that read crtc->state->active outside
	 * this lock cannot fence that power-off on their own.
	 */
	crc = vp->crc_active;
	if (!crc || !vp->vop_enabled) {
		spin_unlock_irqrestore(&vop2->irq_lock, flags);
		return;
	}
	crc_first = crc;

	vop2_crc_resolve_target(vp, &s);
	VOP_CRC_SET(vop2, crc, global_chkout, 1);
	VOP_CRC_SET(vop2, crc, freeze_num, *s.freeze_num);
	VOP_CRC_SET(vop2, crc, key_tie, *s.key_tie);
	VOP_CRC_SET(vop2, crc, key_value_en, *s.key_value_en);

	/*
	 * KEY_VALUE0~3 are shared across all regions of a CRC block. When any
	 * region uses COLOR mode the values must be in expanded-word format
	 * (matching the CRC pixel stream). Since the registers are shared, this
	 * conversion applies to all slots — mixing COLOR and ALPHA key modes
	 * within the same block is not supported.
	 */
	for (i = 0; i < vop2->data->crc_region_nr; i++) {
		if (s.regions[i].enable &&
		    s.regions[i].key_mode == ROCKCHIP_CRC_KEY_COLOR) {
			has_color_key = true;
			break;
		}
	}

	for (i = 0; i < ROCKCHIP_CRC_KEY_VALUE_NR; i++) {
		u32 kv = s.key_values[i];

		if (has_color_key)
			kv = vop2_crc_key_argb_to_expand(kv);
		VOP_CRC_SET_I(vop2, crc, key_value, i, kv);
	}

	for (i = 0; i < vop2->data->crc_region_nr; i++) {
		struct rockchip_crc_region *r = &s.regions[i];
		u32 coord0, coord1;

		if (!r->enable)
			continue;

		coord0 = (r->x1 & 0xffff) | ((r->y1 & 0xffff) << 16);
		coord1 = (r->x2 & 0xffff) | ((r->y2 & 0xffff) << 16);
		VOP_CRC_SET_I(vop2, crc, coord0, i, coord0);
		VOP_CRC_SET_I(vop2, crc, coord1, i, coord1);

		if (r->check_en) {
			VOP_CRC_SET_I(vop2, crc, expect, i, r->expected_crc);
			int_en |= vop2_crc_err_bit(crc, i);
			err_en |= BIT(i);
		}

		if (r->freeze_en) {
			int_en |= vop2_crc_freeze_bit(crc, i);
			freeze_en |= BIT(i);
		}

		if (r->key_mode != ROCKCHIP_CRC_KEY_OFF) {
			key_en |= BIT(i);
			if (r->key_mode == ROCKCHIP_CRC_KEY_COLOR)
				key_mode |= BIT(i);
		}
	}

	if (*s.global_freeze_en) {
		int_en |= BIT(crc->global_freeze_bit);
		VOP_CRC_SET(vop2, crc, global_freeze, 1);
	} else {
		VOP_CRC_SET(vop2, crc, global_freeze, 0);
	}

	/* shadowed enable/mask fields, latched at the next frame start */
	VOP_CRC_SET(vop2, crc, region_chkout,
		    vop2_crc_region_mask(s.regions, vop2->data->crc_region_nr));
	VOP_CRC_SET(vop2, crc, region_key, key_en);
	VOP_CRC_SET(vop2, crc, region_key_mode, key_mode);
	VOP_CRC_SET(vop2, crc, region_freeze, freeze_en);
	VOP_CRC_SET(vop2, crc, region_err, err_en);

	/*
	 * INT_EN is not shadowed: it takes effect the moment it is written,
	 * while everything above only latches at the next frame start (via
	 * vop2_cfg_done() below).  Arming before the latch would let an
	 * event of the still-running old configuration fire immediately and
	 * be reported against the new software arrays.  So: disarm now,
	 * latch and wait for the frame start, then drop whatever the
	 * transition frames latched and arm — from that point on every
	 * event belongs to the new configuration.  Same pattern as the
	 * gamma reload (load_lut -> vop2_cfg_done ->
	 * vop2_wait_for_fs_by_done_bit_status).
	 */
	VOP_CRC_SET(vop2, crc, int_en, 0);
	spin_unlock_irqrestore(&vop2->irq_lock, flags);

	vop2_cfg_done(&vp->rockchip_crtc.crtc);
	vop2_wait_for_fs_by_done_bit_status(vp);

	spin_lock_irqsave(&vop2->irq_lock, flags);

	/*
	 * Re-sample under the lock: set_crc_source() may have detached the
	 * block (or atomic_disable() cleared vop_enabled) while the unlock
	 * window above was waiting for the frame start.  The int_en mask
	 * was computed from crc_first's bit layout; if the active block has
	 * switched to a different one (different irq_stride/err_bit_off),
	 * writing the old mask would arm the wrong interrupt bits — bail
	 * out and let the new source's own vop2_crc_config() arm it.
	 */
	crc = vp->crc_active;
	if (!crc || !vp->vop_enabled || crc != crc_first) {
		spin_unlock_irqrestore(&vop2->irq_lock, flags);
		return;
	}

	vop2_crc_int_clr(vop2, crc, crc->int_clr.mask);
	VOP_CRC_SET(vop2, crc, int_en, int_en);
	spin_unlock_irqrestore(&vop2->irq_lock, flags);
}

static void vop2_crc_disable(struct vop2_video_port *vp)
{
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_crc_regs *crc;
	unsigned long flags;

	spin_lock_irqsave(&vop2->irq_lock, flags);

	/*
	 * Sample the block under the lock: set_crc_source detaches it here.
	 * Also require the VOP to be powered: this is reached from
	 * set_crc_source(NULL) after a crc/data close, which may happen long
	 * after the CRTC was disabled and the VOP powered off — skipping the
	 * MMIO quiesce is fine there, the block is re-armed from the software
	 * arrays on the next atomic_enable().
	 */
	crc = vp->crc_active;
	if (!crc || !vp->vop_enabled) {
		spin_unlock_irqrestore(&vop2->irq_lock, flags);
		return;
	}

	VOP_CRC_SET(vop2, crc, int_en, 0);
	/* leave no sticky event behind for the next configuration */
	vop2_crc_int_clr(vop2, crc, crc->int_clr.mask);
	VOP_CRC_SET(vop2, crc, region_chkout, 0);
	VOP_CRC_SET(vop2, crc, region_key, 0);
	VOP_CRC_SET(vop2, crc, region_key_mode, 0);
	VOP_CRC_SET(vop2, crc, region_freeze, 0);
	VOP_CRC_SET(vop2, crc, region_err, 0);
	VOP_CRC_SET(vop2, crc, global_freeze, 0);
	VOP_CRC_SET(vop2, crc, global_chkout, 0);
	spin_unlock_irqrestore(&vop2->irq_lock, flags);

	vop2_cfg_done(&vp->rockchip_crtc.crtc);
}

/*
 * Attach/detach the CRC block serviced by this VP.  crc_active and
 * crc_source_win are read by the IRQ handler and by every
 * vop2_crc_resolve_target() call under vop2->irq_lock, so all updates
 * must hold the same lock.  vop2_crc_config()/vop2_crc_disable() take
 * irq_lock internally and must stay outside of it.
 *
 * crc_target_win is cleared on every attach/detach so that a stale
 * pre-activation target left by a previous plane source selection does
 * not misroute the CRTC source's config through vop2_crc_resolve_target()
 * (which falls back to crc_target_win when crc_source_win is NULL).
 */
static void vop2_crc_set_target(struct vop2_video_port *vp,
				const struct vop2_crc_regs *crc,
				struct vop2_win *win)
{
	unsigned long flags;

	spin_lock_irqsave(&vp->vop2->irq_lock, flags);
	vp->crc_active = crc;
	vp->crc_source_win = win;
	vp->crc_target_win = NULL;
	spin_unlock_irqrestore(&vp->vop2->irq_lock, flags);
}

/*
 * Update vp->vop_enabled under irq_lock, pairing with the check inside
 * vop2_crc_config()/vop2_crc_disable().  Called from atomic_enable()
 * (VOP powered) and atomic_disable() (before vop2_disable() powers it
 * off).
 */
static void vop2_crc_set_vop_enabled(struct vop2_video_port *vp, bool en)
{
	struct vop2 *vop2 = vp->vop2;
	unsigned long flags;

	spin_lock_irqsave(&vop2->irq_lock, flags);
	vp->vop_enabled = en;
	spin_unlock_irqrestore(&vop2->irq_lock, flags);
}

/*
 * Service the CRC interrupt status of a block: per-region ERR/FREEZE bits
 * and the global FREEZE bit. Accumulate counts, report (rate-limited) and clear.
 *
 * The block descriptor, the source name and the config are sampled under
 * irq_lock: vop2_crtc_set_crc_source() detaches the block (crc_active /
 * crc_source_win cleared) under the same lock, so sampling before it would
 * risk dereferencing a detached descriptor.  The process-context writers
 * (debugfs handlers, set_crc_source re-arm) update the same arrays under
 * this lock.  The rate-limited warnings are emitted after unlocking.
 */
static bool vop2_crc_irq_handler_block(struct vop2_video_port *vp)
{
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_crc_regs *crc;
	const char *name = "crtc";
	struct vop2_crc_src s;
	u32 mismatch_exp[ROCKCHIP_CRC_REGION_NR] = {};
	u32 mismatch_hw[ROCKCHIP_CRC_REGION_NR] = {};
	u32 mismatch_got[ROCKCHIP_CRC_REGION_NR] = {};
	u32 status;
	u32 freeze_num = 0;
	unsigned long flags;
	int i;

	spin_lock_irqsave(&vop2->irq_lock, flags);

	/*
	 * Re-check under the lock: set_crc_source() may have detached the
	 * block since the caller's unlocked fast-path check.
	 */
	crc = vp->crc_active;
	if (!crc) {
		spin_unlock_irqrestore(&vop2->irq_lock, flags);
		return false;
	}

	status = vop2_read_reg(vop2, 0, &crc->int_status);
	if (!status) {
		spin_unlock_irqrestore(&vop2->irq_lock, flags);
		return false;
	}

	freeze_num = vop2_read_reg(vop2, 0, &crc->freeze_num);

	if (vp->crc_source_win)
		name = vp->crc_source_win->name;

	vop2_crc_resolve_target(vp, &s);

	for (i = 0; i < vop2->data->crc_region_nr; i++) {
		if (status & vop2_crc_err_bit(crc, i)) {
			s.mismatch_cnt[i]++;
			mismatch_exp[i] = s.regions[i].expected_crc;
			mismatch_hw[i] = vop2_readl(vop2, crc->expect[i].offset);
			mismatch_got[i] = vop2_readl(vop2, crc->region_value[i].offset);
		}
		if (status & vop2_crc_freeze_bit(crc, i))
			s.freeze_cnt[i]++;
	}

	if (status & BIT(crc->global_freeze_bit))
		(*s.global_freeze_cnt)++;

	/* write-1-to-clear (no write-mask on INT_CLR, unlike INT_EN) */
	vop2_crc_int_clr(vop2, crc, status);

	spin_unlock_irqrestore(&vop2->irq_lock, flags);

	for (i = 0; i < vop2->data->crc_region_nr; i++) {
		if (status & vop2_crc_err_bit(crc, i))
			dev_warn_ratelimited(vop2->dev, "CRC mismatch on %s region%d: expected %#010x (hw %#010x), got %#010x\n",
					     name, i, mismatch_exp[i], mismatch_hw[i],
					     mismatch_got[i]);
		if (status & vop2_crc_freeze_bit(crc, i))
			dev_warn_ratelimited(vop2->dev, "CRC freeze on %s region%d (same image for at least %u frames)\n",
					     name, i, freeze_num);
	}

	if (status & BIT(crc->global_freeze_bit))
		dev_warn_ratelimited(vop2->dev, "CRC freeze on %s global (same image for at least %u frames)\n",
				     name, freeze_num);

	return true;
}

/*
 * Top-level CRC interrupt handler, called from the VOP ISR. Only the currently
 * active CRC block (crc_active != NULL) can fire, so check that one. Returns
 * IRQ_HANDLED if a CRC mismatch interrupt was serviced.
 */
static irqreturn_t vop2_crc_irq_handler(struct vop2 *vop2)
{
	struct vop2_video_port *vp;
	irqreturn_t ret = IRQ_NONE;
	int i;

	if (!vop2->data->crc_region_nr)
		return IRQ_NONE;

	for (i = 0; i < vop2->data->nr_vps; i++) {
		vp = &vop2->vps[i];
		if (!vp->crc_active)
			continue;
		if (vop2_crc_irq_handler_block(vp))
			ret = IRQ_HANDLED;
	}

	return ret;
}

/*
 * Per-VP variant for the vop3 VP irq: the interrupt is routed to this VP,
 * so only its own CRC block needs to be checked.
 */
static irqreturn_t vop2_crc_irq_handler_vp(struct vop2_video_port *vp)
{
	if (!vp->vop2->data->crc_region_nr || !vp->crc_active)
		return IRQ_NONE;

	return vop2_crc_irq_handler_block(vp) ? IRQ_HANDLED : IRQ_NONE;
}

/*
 * phys_id is used to identify a main window(Cluster Win/Smart Win, not
 * include the sub win of a cluster or the multi area) that can do
 * overlay in main overlay stage.
 */
static struct vop2_win *vop2_find_win_by_phys_id(struct vop2 *vop2, uint8_t phys_id)
{
	struct vop2_win *win;
	int i;

	for (i = 0; i < vop2->registered_num_wins; i++) {
		win = &vop2->win[i];
		if (win->phys_id == phys_id)
			return win;
	}

	return NULL;
}

/*
 * Check whether any active plane attached to the video port has an
 * SDR eotf, which indicates that sdr2hdr conversion is needed.
 */
static inline bool vop2_vp_has_sdr_layer(struct vop2 *vop2, unsigned long win_mask)
{
	struct vop2_win *win;
	struct drm_plane_state *pstate;
	struct vop2_plane_state *vpstate;
	int phys_id;

	for_each_set_bit(phys_id, &win_mask, ROCKCHIP_MAX_LAYER) {
		win = vop2_find_win_by_phys_id(vop2, phys_id);
		pstate = win->base.state;
		vpstate = to_vop2_plane_state(pstate);

		if (!vop2_plane_active(pstate))
			continue;

		if (vpstate->eotf != HDMI_EOTF_SMPTE_ST2084 &&
		    vpstate->eotf != HDMI_EOTF_BT_2100_HLG)
			return true;
	}

	return false;
}

static struct vop2_power_domain *vop2_find_pd_by_id(struct vop2 *vop2, uint16_t id)
{
	struct vop2_power_domain *pd, *n;

	list_for_each_entry_safe(pd, n, &vop2->pd_list_head, list) {
		if (pd->data->id == id)
			return pd;
	}

	return NULL;
}

static const struct vop2_connector_if_data *vop2_find_connector_if_data(struct vop2 *vop2, int id)
{
	const struct vop2_connector_if_data *if_data;
	int i;

	for (i = 0; i < vop2->data->nr_conns; i++) {
		if_data = &vop2->data->conn[i];
		if (if_data->id == id)
			return if_data;
	}

	return NULL;
}

static struct drm_crtc *vop2_find_crtc_by_plane_mask(struct vop2 *vop2, uint8_t phys_id)
{
	struct vop2_video_port *vp;
	int i;

	for (i = 0; i < vop2->data->nr_vps; i++) {
		vp = &vop2->vps[i];
		if (vp->plane_mask & BIT(phys_id))
			return &vp->rockchip_crtc.crtc;
	}

	return NULL;
}

static u32 rk3562_vop2_get_csu_div(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	unsigned long aclk_rate = 0, dclk_rate = 0;
	u32 csu_div;

	aclk_rate = clk_get_rate(vp->vop2->aclk);
	dclk_rate = clk_get_rate(vp->dclk);
	if (!dclk_rate)
		return 0;

	/* aclk > 1/2 * dclk */
	csu_div = (aclk_rate - 1) * 2 / dclk_rate;

	return csu_div;
}

static u32 rk3576_vop2_get_csu_div(struct drm_crtc *crtc, struct dmcfreq_vop_info *vop_bw_info)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct drm_display_mode *adjusted_mode = &crtc->state->adjusted_mode;
	u32 csu_div;

	if (vp->vop2->aclk_mode == ROCKCHIP_VOP_ACLK_NORMAL_MODE) {
		if (adjusted_mode->crtc_clock < 250000) {
			if (vop_bw_info->plane_num == 1)
				csu_div = 3;
			else if (vop_bw_info->plane_num == 2)
				csu_div = 2;
			else
				csu_div = 1;
		} else {
			csu_div = 1;
		}
	} else {
		csu_div = 1;
	}

	return csu_div;
}

static int vop2_set_aclk_rate(struct drm_crtc *crtc,
			      enum rockchip_drm_vop_aclk_mode aclk_mode,
			      struct dmcfreq_vop_info *vop_bw_info)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct drm_crtc *first_active_crtc = NULL;
	int i = 0, ret = 0;
	u32 csu_div = 0;

	/* all vp/crtc share one vop aclk, so only need to set once */
	for (i = 0; i < vop2->data->nr_vps; i++) {
		if (vop2->vps[i].rockchip_crtc.crtc.state &&
		    vop2->vps[i].rockchip_crtc.crtc.state->active) {
			first_active_crtc = &vop2->vps[i].rockchip_crtc.crtc;
			break;
		}
	}
	if (first_active_crtc != crtc)
		return 0;

	vop2->aclk_target_freq = vop2->aclk_mode_rate[aclk_mode];

#ifdef CONFIG_PM_DEVFREQ
	if (vop2->devfreq) {
		mutex_lock(&vop2->devfreq->lock);
		ret = update_devfreq(vop2->devfreq);
		mutex_unlock(&vop2->devfreq->lock);
		if (ret)
			dev_err(vop2->dev, "failed to set rate %lu\n", vop2->aclk_target_freq);
	}
#endif
	vop2->aclk_mode = aclk_mode;

	if (vop2->csu_aclk && vop_bw_info) {
		if (vop2->version == VOP_VERSION_RK3562) {
			csu_div = rk3562_vop2_get_csu_div(crtc);
		} else if (vop2->version == VOP_VERSION_RK3572) {
			u32 csu_threshold = 0;

			csu_div = 4; /* use div4 by default */
			/*
			 * csu_threshold control entering AutoCS after some cycles when VOP is idle,
			 * measured by origin clkin[VOP aclk].
			 */
			if (vop2->aclk_mode == ROCKCHIP_VOP_ACLK_ADVANCED_MODE)
				csu_threshold = 0x4ff;
			else
				csu_threshold = 0x40;
			if (csu_threshold != vop2->csu_threshold) {
				rockchip_csu_set_threshold(vop2->csu_aclk, 0, csu_threshold);
				rockchip_drm_dbg(vop2->dev, VOP_DEBUG_CLK,
						 "Set aclk auto cs threshold from %d to %d",
						 vop2->csu_threshold, csu_threshold);
			}
			vop2->csu_threshold = csu_threshold;
		} else if (vop2->version == VOP_VERSION_RK3576) {
			csu_div = rk3576_vop2_get_csu_div(crtc, vop_bw_info);
		}
		if (csu_div != vop2->csu_div) {
			rockchip_csu_set_div(vop2->csu_aclk, csu_div);
			rockchip_drm_dbg(vop2->dev, VOP_DEBUG_CLK,
					 "Set aclk auto cs div from %d to %d, aclk rate:%ld, aclk mode:%d",
					 vop2->csu_div, csu_div, clk_get_rate(vop2->aclk),
					 vop2->aclk_mode);
		}
		vop2->csu_div = csu_div;
	}

	return 0;
}

static int vop2_clk_reset(struct reset_control *rstc)
{
	int ret;

	if (!rstc)
		return 0;

	ret = reset_control_assert(rstc);
	if (ret < 0)
		DRM_WARN("failed to assert reset\n");
	udelay(10);
	ret = reset_control_deassert(rstc);
	if (ret < 0)
		DRM_WARN("failed to deassert reset\n");

	return ret;
}

static void vop2_load_hdr2sdr_table(struct vop2_video_port *vp)
{
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	const struct vop_hdr_table *table = vp_data->hdr_table;
	const struct vop2_video_port_regs *regs = vp->regs;
	uint32_t hdr2sdr_eetf_oetf_yn[33];
	int i;

	for (i = 0; i < 33; i++)
		hdr2sdr_eetf_oetf_yn[i] = table->hdr2sdr_eetf_yn[i] +
				(table->hdr2sdr_bt1886oetf_yn[i] << 16);

	for (i = 0; i < 33; i++)
		vop2_writel(vop2, regs->hdr2sdr_eetf_oetf_y0_offset + i * 4,
			    hdr2sdr_eetf_oetf_yn[i]);

	for (i = 0; i < 9; i++)
		vop2_writel(vop2, regs->hdr2sdr_sat_y0_offset + i * 4,
			    table->hdr2sdr_sat_yn[i]);
}

static void vop2_load_sdr2hdr_table(struct vop2_video_port *vp, int sdr2hdr_tf)
{
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	const struct vop_hdr_table *table = vp_data->hdr_table;
	const struct vop2_video_port_regs *regs = vp->regs;
	uint32_t sdr2hdr_eotf_oetf_yn[65];
	uint32_t sdr2hdr_oetf_dx_dxpow[64];
	int i, bt1886_eotf_coe = 1;

	for (i = 0; i < 65; i++) {
		/*
		 * rk3568/rk3588 sdr2hdr bt1886 eotf dx << 1 by mistake, so add
		 * bt1886_eotf_coe to adapt it.
		 */
		if (i == 64)
			bt1886_eotf_coe = 0;

		if (sdr2hdr_tf == SDR2HDR_FOR_BT2020)
			sdr2hdr_eotf_oetf_yn[i] =
				(table->sdr2hdr_bt1886eotf_yn_for_bt2020[i] << bt1886_eotf_coe) +
				(table->sdr2hdr_st2084oetf_yn_for_bt2020[i] << 18);
		else if (sdr2hdr_tf == SDR2HDR_FOR_HDR)
			sdr2hdr_eotf_oetf_yn[i] =
				(table->sdr2hdr_bt1886eotf_yn_for_hdr[i] << bt1886_eotf_coe) +
				(table->sdr2hdr_st2084oetf_yn_for_hdr[i] << 18);
		else if (sdr2hdr_tf == SDR2HDR_FOR_HLG_HDR)
			sdr2hdr_eotf_oetf_yn[i] =
				(table->sdr2hdr_bt1886eotf_yn_for_hlg_hdr[i] << bt1886_eotf_coe) +
				(table->sdr2hdr_st2084oetf_yn_for_hlg_hdr[i] << 18);
	}

	for (i = 0; i < 65; i++)
		vop2_writel(vop2, regs->sdr2hdr_eotf_oetf_y0_offset + i * 4,
			    sdr2hdr_eotf_oetf_yn[i]);

	for (i = 0; i < 64; i++) {
		sdr2hdr_oetf_dx_dxpow[i] = table->sdr2hdr_st2084oetf_dxn[i] +
				(table->sdr2hdr_st2084oetf_dxn_pow2[i] << 16);
		vop2_writel(vop2, regs->sdr2hdr_oetf_dx_pow1_offset + i * 4,
			    sdr2hdr_oetf_dx_dxpow[i]);
	}

	for (i = 0; i < 63; i++)
		vop2_writel(vop2, regs->sdr2hdr_oetf_xn1_offset + i * 4,
			    table->sdr2hdr_st2084oetf_xn[i]);
}

static void vop2_load_bcsh_csc_coe(struct vop2 *vop2, uint32_t offset,
				   struct post_csc_coef *csc_coef)
{
	int i = 0;
	u32 val[VOP2_CSC_COE_NUM] = {0};

	val[0] = (u32)csc_coef->csc_coef00 << 16;
	val[1] = (u32)csc_coef->csc_coef02 << 16 | ((u32)csc_coef->csc_coef01 & 0xffff);
	val[2] = (u32)csc_coef->csc_coef11 << 16 | ((u32)csc_coef->csc_coef10 & 0xffff);
	val[3] = (u32)csc_coef->csc_coef20 << 16 | ((u32)csc_coef->csc_coef12 & 0xffff);
	val[4] = (u32)csc_coef->csc_coef22 << 16 | ((u32)csc_coef->csc_coef21 & 0xffff);
	val[5] = (u32)csc_coef->csc_dc0;
	val[6] = (u32)csc_coef->csc_dc1;
	val[7] = (u32)csc_coef->csc_dc2;

	for (i = 0; i < VOP2_CSC_COE_NUM; i++)
		vop2_writel(vop2, offset + i * 4, val[i]);
}

static void vop2_load_csc_coe(struct vop2 *vop2, uint32_t offset, struct post_csc_coef *csc_coef)
{
	int i = 0;
	u32 val[VOP2_CSC_COE_NUM] = {0};

	val[0] = (u32)csc_coef->csc_coef01 << 16 | ((u32)csc_coef->csc_coef00 & 0xffff);
	val[1] = (u32)csc_coef->csc_coef10 << 16 | ((u32)csc_coef->csc_coef02 & 0xffff);
	val[2] = (u32)csc_coef->csc_coef12 << 16 | ((u32)csc_coef->csc_coef11 & 0xffff);
	val[3] = (u32)csc_coef->csc_coef21 << 16 | ((u32)csc_coef->csc_coef20 & 0xffff);
	val[4] = (u32)csc_coef->csc_coef22;
	val[5] = (u32)csc_coef->csc_dc0;
	val[6] = (u32)csc_coef->csc_dc1;
	val[7] = (u32)csc_coef->csc_dc2;

	for (i = 0; i < VOP2_CSC_COE_NUM; i++)
		vop2_writel(vop2, offset + i * 4, val[i]);
}

static bool vop2_fs_irq_is_pending(struct vop2_video_port *vp)
{
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	const struct vop_intr *intr = vp_data->intr;

	return VOP_INTR_GET_TYPE(vop2, intr, status, FS_FIELD_INTR);
}

static uint32_t vop2_read_vcnt(struct vop2_video_port *vp)
{
	struct vop2 *vop2 = vp->vop2;
	uint32_t vcnt0, vcnt1;
	int i = 0;

	for (i = 0; i < 10; i++) {
		vcnt0 = VOP_MODULE_GET(vop2, vp, dsp_vcnt);
		vcnt1 = VOP_MODULE_GET(vop2, vp, dsp_vcnt);

		if ((vcnt1 - vcnt0) <= 1)
			break;
	}

	if (i == 10) {
		DRM_DEV_ERROR(vp->vop2->dev, "read VP%d vcnt error: %d %d\n", vp->id, vcnt0, vcnt1);
		vcnt1 = VOP_MODULE_GET(vop2, vp, dsp_vcnt);
	}

	return vcnt1;
}

static void vop2_wait_for_irq_handler(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	bool pending;
	int ret;

	/*
	 * Spin until frame start interrupt status bit goes low, which means
	 * that interrupt handler was invoked and cleared it. The timeout of
	 * 10 msecs is really too long, but it is just a safety measure if
	 * something goes really wrong. The wait will only happen in the very
	 * unlikely case of a vblank happening exactly at the same time and
	 * shouldn't exceed microseconds range.
	 */
	ret = readx_poll_timeout_atomic(vop2_fs_irq_is_pending, vp, pending,
					!pending, VOP2_READ_POLL_DELAY_US, 10 * 1000);
	if (ret)
		DRM_DEV_ERROR(vop2->dev, "VOP vblank IRQ stuck for 10 ms\n");

	if (vop2->merge_irq)
		synchronize_irq(vop2->irq);
	else
		synchronize_irq(vp->irq);
}

static bool vop2_vp_done_bit_status(struct vop2_video_port *vp)
{
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_video_port_data *vp_data = &vop2->data->vp[vp->id];
	u32 sys_cfg_done_shift = vp_data->regs->sys_cfg_done.shift;
	u32 done_bits;

	/*
	 * The CFG_DONE status location differs by platform:
	 * 1. VPs with a reserved physical plane: global RK3568_REG_CFG_DONE,
	 *    bit position from vp_data->regs->sys_cfg_done.shift.
	 * 2. rk3572 and later VOP3: per-VP module field via VOP_MODULE_GET.
	 * 3. Older platforms: global RK3568_REG_CFG_DONE, bit position vp->id.
	 */
	if (vp->reserved_plane_phy_id != ROCKCHIP_VOP2_PHY_ID_INVALID)
		done_bits = vop2_readl(vop2, RK3568_REG_CFG_DONE) & BIT(sys_cfg_done_shift);
	else if (vop2->version >= VOP_VERSION_RK3572)
		done_bits = VOP_MODULE_GET(vop2, vp, cfg_done);
	else
		done_bits = vop2_readl(vop2, RK3568_REG_CFG_DONE) & BIT(vp->id);

	/*
	 * When done bit is 0, indicate current frame is take effect.
	 */
	return done_bits == 0 ? true : false;
}

static void vop2_wait_for_fs_by_done_bit_status(struct vop2_video_port *vp)
{
	struct vop2 *vop2 = vp->vop2;
	bool done_bit;
	int ret;

	ret = readx_poll_timeout_atomic(vop2_vp_done_bit_status, vp, done_bit,
					done_bit, VOP2_READ_POLL_DELAY_US, 100 * 1000);
	if (ret)
		DRM_DEV_ERROR(vop2->dev, "wait vp%d done bit status timeout, vcnt: %d\n",
			      vp->id, vop2_read_vcnt(vp));
}

static uint16_t vop2_read_port_mux(struct vop2 *vop2)
{
	return vop2_readl(vop2, RK3568_OVL_PORT_SEL) & 0xffff;
}

static void vop2_wait_for_port_mux_done(struct vop2 *vop2)
{
	uint16_t port_mux_cfg;
	int ret;

	/*
	 * Spin until the previous port_mux figuration
	 * is done.
	 */
	ret = readx_poll_timeout_atomic(vop2_read_port_mux, vop2, port_mux_cfg,
					port_mux_cfg == vop2->port_mux_cfg,
					VOP2_READ_POLL_DELAY_US, 50 * 1000);
	if (ret)
		DRM_DEV_ERROR(vop2->dev, "wait port_mux done timeout: 0x%x--0x%x\n",
			      port_mux_cfg, vop2->port_mux_cfg);
}

static u32 vop2_read_layer_cfg(struct vop2 *vop2)
{
	return vop2_readl(vop2, RK3568_OVL_LAYER_SEL);
}

static void vop2_wait_for_layer_cfg_done(struct vop2 *vop2, u32 cfg)
{
	u32 atv_layer_cfg;
	int ret;

	/*
	 * Spin until the previous layer configuration is done.
	 */
	ret = readx_poll_timeout_atomic(vop2_read_layer_cfg, vop2, atv_layer_cfg,
					atv_layer_cfg == cfg, VOP2_READ_POLL_DELAY_US, 50 * 1000);
	if (ret)
		DRM_DEV_ERROR(vop2->dev, "wait layer cfg done timeout: 0x%x--0x%x\n",
			      atv_layer_cfg, cfg);
}

static int32_t vop2_pending_done_bits(struct vop2_video_port *vp)
{
	struct vop2 *vop2 = vp->vop2;
	struct drm_display_mode *adjusted_mode;
	struct vop2_video_port *done_vp;
	uint32_t done_bits, done_bits_bak;
	uint32_t vp_id;
	uint32_t vcnt;

	done_bits = vop2_readl(vop2, RK3568_REG_CFG_DONE) & 0x7;
	done_bits_bak = done_bits;

	/* no done bit, so no need to wait config done take effect */
	if (done_bits == 0)
		return 0;

	vp_id = ffs(done_bits) - 1;
	/* done bit is same with current vp config done, so no need to wait */
	if (hweight32(done_bits) == 1 && vp_id == vp->id)
		return 0;

	/* have the other one different vp, wait for config done take effect */
	if (hweight32(done_bits) == 1 ||
	    (hweight32(done_bits) == 2 && (done_bits & BIT(vp->id)))) {
		/* two done bit, clear current vp done bit and find the other done bit vp */
		if (done_bits & BIT(vp->id))
			done_bits &= ~BIT(vp->id);
		vp_id = ffs(done_bits) - 1;
		done_vp = &vop2->vps[vp_id];
		adjusted_mode = &done_vp->rockchip_crtc.crtc.state->adjusted_mode;
		vcnt = vop2_read_vcnt(done_vp);
		if (adjusted_mode->flags & DRM_MODE_FLAG_INTERLACE)
			vcnt >>= 1;
		/* if close to the last 1/8 frame, wait to next frame */
		if (vcnt > (adjusted_mode->crtc_vtotal * 7 >> 3)) {
			vop2_wait_for_fs_by_done_bit_status(done_vp);
			done_bits = 0;
		}
	} else { /* exist the other two vp done bit */
		struct drm_display_mode *first_mode, *second_mode;
		struct vop2_video_port *first_done_vp, *second_done_vp, *wait_vp;
		uint32_t first_vp_id, second_vp_id;
		uint32_t first_vp_vcnt, second_vp_vcnt;
		uint32_t first_vp_left_vcnt, second_vp_left_vcnt;
		uint32_t first_vp_left_time, second_vp_left_time;
		uint32_t first_vp_safe_time, second_vp_safe_time;
		unsigned int vrefresh;

		first_vp_id = ffs(done_bits) - 1;
		first_done_vp = &vop2->vps[first_vp_id];
		first_mode = &first_done_vp->rockchip_crtc.crtc.state->adjusted_mode;
		/* set last 1/8 frame time as safe section */
		vrefresh = drm_mode_vrefresh(first_mode);
		if (!vrefresh) {
			WARN(1, "%s first vp:%d vrefresh is zero\n", __func__, first_vp_id);
			vrefresh = 60;
		}
		first_vp_safe_time = (1000000 / vrefresh) >> 3;

		done_bits &= ~BIT(first_vp_id);
		second_vp_id = ffs(done_bits) - 1;
		second_done_vp = &vop2->vps[second_vp_id];
		second_mode = &second_done_vp->rockchip_crtc.crtc.state->adjusted_mode;
		/* set last 1/8 frame time as safe section */
		vrefresh = drm_mode_vrefresh(second_mode);
		if (!vrefresh) {
			WARN(1, "%s second vp:%d vrefresh is zero\n", __func__, second_vp_id);
			vrefresh = 60;
		}
		second_vp_safe_time = (1000000 / vrefresh) >> 3;

		first_vp_vcnt = vop2_read_vcnt(first_done_vp);
		if (first_mode->flags & DRM_MODE_FLAG_INTERLACE)
			first_vp_vcnt >>= 1;
		second_vp_vcnt = vop2_read_vcnt(second_done_vp);
		if (second_mode->flags & DRM_MODE_FLAG_INTERLACE)
			second_vp_vcnt >>= 1;

		first_vp_left_vcnt = first_mode->crtc_vtotal - first_vp_vcnt;
		second_vp_left_vcnt = second_mode->crtc_vtotal - second_vp_vcnt;
		first_vp_left_time = vop2_line_to_time(first_mode, first_vp_left_vcnt);
		second_vp_left_time = vop2_line_to_time(second_mode, second_vp_left_vcnt);

		/* if the two vp both at safe section, no need to wait */
		if (first_vp_left_time > first_vp_safe_time &&
		    second_vp_left_time > second_vp_safe_time)
			return done_bits_bak;

		if (first_vp_left_time > second_vp_left_time) {
			if ((first_vp_left_time - second_vp_left_time) > first_vp_safe_time)
				wait_vp = second_done_vp;
			else
				wait_vp = first_done_vp;
		} else {
			if ((second_vp_left_time - first_vp_left_time) > second_vp_safe_time)
				wait_vp = first_done_vp;
			else
				wait_vp = second_done_vp;
		}

		vop2_wait_for_fs_by_done_bit_status(wait_vp);

		done_bits = vop2_readl(vop2, RK3568_REG_CFG_DONE) & 0x7;
	}
	return done_bits;
}

static inline void rk3588_vop2_dsc_cfg_done(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct vop2_dsc *dsc = &vop2->dscs[vcstate->dsc_id];

	if (vcstate->output_flags & ROCKCHIP_OUTPUT_DUAL_CHANNEL_LEFT_RIGHT_MODE) {
		dsc = &vop2->dscs[0];
		if (vcstate->dsc_enable)
			VOP_MODULE_SET(vop2, dsc, dsc_cfg_done, 1);
		dsc = &vop2->dscs[1];
		if (vcstate->dsc_enable)
			VOP_MODULE_SET(vop2, dsc, dsc_cfg_done, 1);
	} else {
		if (vcstate->dsc_enable)
			VOP_MODULE_SET(vop2, dsc, dsc_cfg_done, 1);
	}
}

static inline void rk3568_vop2_cfg_done(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	uint32_t done_bits;
	uint32_t val;
	u32 old_layer_sel_val, cfg_layer_sel_val;
	struct vop2_layer *layer = &vop2->layers[0];
	u32 layer_sel_offset = layer->regs->layer_sel.offset;

	/*
	 * This is a workaround, the config done bits of VP0,
	 * VP1, VP2 on RK3568 stands on the first three bits
	 * on REG_CFG_DONE register without mask bit.
	 * If two or three config done events happens one after
	 * another in a very shot time, the flowing config done
	 * write may override the previous config done bit before
	 * it take effect:
	 * 1: config done 0x8001 for VP0
	 * 2: config done 0x8002 for VP1
	 *
	 * 0x8002 may override 0x8001 before it take effect.
	 *
	 * So we do a read | write here.
	 *
	 */
	done_bits = vop2_pending_done_bits(vp);
	val = RK3568_VOP2_GLB_CFG_DONE_EN | BIT(vp->id) | done_bits;
	old_layer_sel_val = vop2_readl(vop2, layer_sel_offset);
	cfg_layer_sel_val = vop2->regsbak[layer_sel_offset >> 2];
	/**
	 * This is rather low probability for miss some done bit.
	 */
	val |= vop2_readl(vop2, RK3568_REG_CFG_DONE) & 0x7;

	rockchip_drm_dbg(vop2->dev, VOP_DEBUG_CFG_DONE, "cfg_done: 0x%x\n", val);

	vop2_writel(vop2, 0, val);

	/**
	 * Make sure the layer sel is take effect when it's updated.
	 */
	if (old_layer_sel_val != cfg_layer_sel_val) {
		vp->layer_sel_update = true;
		vop2_wait_for_fs_by_done_bit_status(vp);
		DRM_DEV_DEBUG(vop2->dev, "vp%d need to wait fs as old layer_sel val[0x%x] != new val[0x%x]\n",
			      vp->id, old_layer_sel_val, cfg_layer_sel_val);
	}
}

static inline void rk3588_vop2_cfg_done(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	const struct vop2_video_port_data *vp_data = &vp->vop2->data->vp[vp->id];
	struct vop2 *vop2 = vp->vop2;
	uint32_t sys_cfg_done_shift = vp_data->regs->sys_cfg_done.shift;
	uint32_t val = 0;

	if (vp->reserved_plane_phy_id != ROCKCHIP_VOP2_PHY_ID_INVALID) {
		if (vop2->version < VOP_VERSION_RK3572)
			vop2_writel(vop2, RK3588_SYS_WIN_REG_CFG_DONE,
				    vp->win_cfg_done_bits | (vp->win_cfg_done_bits << 16));
		val = RK3568_VOP2_GLB_CFG_DONE_EN | RK3568_VOP2_WB_CFG_DONE |
		      (RK3568_VOP2_WB_CFG_DONE << 16) | BIT(sys_cfg_done_shift) |
		      (BIT(sys_cfg_done_shift) << 16);
		vop2_writel(vop2, 0, val);
		rockchip_drm_dbg(vop2->dev, VOP_DEBUG_CFG_DONE, "win cfg_done_bits:0x%x\n",
				 vp->win_cfg_done_bits);
	} else if (vop2->version >= VOP_VERSION_RK3572) {
		VOP_MODULE_SET(vop2, vp, cfg_done, 1);
		rockchip_drm_dbg(vop2->dev, VOP_DEBUG_CFG_DONE, "cfg_done\n");
	} else {
		val = RK3568_VOP2_GLB_CFG_DONE_EN | BIT(vp->id) | (BIT(vp->id) << 16);
		if (vcstate->splice_mode)
			val |= BIT(vp_data->splice_vp_id) | (BIT(vp_data->splice_vp_id) << 16);
		vop2_writel(vop2, 0, val);
		rockchip_drm_dbg(vop2->dev, VOP_DEBUG_CFG_DONE, "cfg_done:0x%x\n", val);
	}
}

static inline void vop2_wb_cfg_done(struct vop2_video_port *vp)
{
	struct vop2 *vop2 = vp->vop2;
	uint32_t val = RK3568_VOP2_WB_CFG_DONE | (RK3568_VOP2_WB_CFG_DONE << 16) |
		       RK3568_VOP2_GLB_CFG_DONE_EN;
	uint32_t done_bits;
	unsigned long flags;

	if (vop2->version == VOP_VERSION_RK3568) {
		spin_lock_irqsave(&vop2->irq_lock, flags);
		done_bits = vop2_pending_done_bits(vp);
		val |= done_bits;
		vop2_writel(vop2, 0, val);
		spin_unlock_irqrestore(&vop2->irq_lock, flags);
	} else {
		vop2_writel(vop2, 0, val);
	}

}

static inline void vop2_cfg_done(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;

	if (vop2->version == VOP_VERSION_RK3568)
		return rk3568_vop2_cfg_done(crtc);
	else
		return rk3588_vop2_cfg_done(crtc);
}

/*
 * A PD can power off by vsync when it's module attached to
 * a activated VP.
 */
static uint32_t vop2_power_domain_can_off_by_vsync(struct vop2_power_domain *pd)
{
	struct vop2 *vop2 = pd->vop2;

	if (vop2->active_vp_mask & pd->vp_mask)
		return true;
	else
		return false;
}

static uint32_t rk3576_power_domain_status(struct vop2_power_domain *pd)
{
	struct vop2 *vop2 = pd->vop2;

	if (vop2_read_grf_reg(vop2->sys_pmu, &pd->data->regs->bisr_en_status) &&
	    vop2_read_grf_reg(vop2->sys_grf, &pd->data->regs->otp_bisr_en_status))
		return vop2_read_grf_reg(vop2->sys_pmu, &pd->data->regs->pmu_status);
	else
		return vop2_read_grf_reg(vop2->sys_pmu, &pd->data->regs->status) ? 0 : 1;
}

/*
 * Read VOP internal power domain on/off status.
 * We should query BISR_STS register in PMU for
 * power up/down status when memory repair is enabled.
 * Return value: 1 for power on, 0 for power off;
 */
static uint32_t vop2_power_domain_status(struct vop2_power_domain *pd)
{
	struct vop2 *vop2 = pd->vop2;

	if (vop2->version == VOP_VERSION_RK3576)
		return rk3576_power_domain_status(pd);

	if (vop2_read_grf_reg(vop2->sys_pmu, &pd->data->regs->bisr_en_status))
		return vop2_read_grf_reg(vop2->sys_pmu, &pd->data->regs->pmu_status);
	else
		return vop2_read_reg(vop2, 0, &pd->data->regs->status) ? 0 : 1;
}

static void vop2_wait_power_domain_off(struct vop2_power_domain *pd)
{
	struct vop2 *vop2 = pd->vop2;
	int val;
	int ret;

	ret = readx_poll_timeout_atomic(vop2_power_domain_status, pd, val,
					!val, VOP2_READ_POLL_DELAY_US, 50 * 1000);

	if (ret)
		DRM_DEV_ERROR(vop2->dev, "wait pd%d off timeout power_ctrl: 0x%x\n",
			      ffs(pd->data->id) - 1, vop2_readl(vop2, 0x34));
}

static void vop2_wait_power_domain_on(struct vop2_power_domain *pd)
{
	struct vop2 *vop2 = pd->vop2;
	int val;
	int ret;

	ret = readx_poll_timeout_atomic(vop2_power_domain_status, pd, val,
					val, VOP2_READ_POLL_DELAY_US, 50 * 1000);
	if (ret)
		DRM_DEV_ERROR(vop2->dev, "wait pd%d on timeout power_ctrl: 0x%x\n",
			      ffs(pd->data->id) - 1, vop2_readl(vop2, 0x34));
}

/*
 * Power domain on take effect immediately
 */
static void vop2_power_domain_on(struct vop2_power_domain *pd)
{
	struct vop2 *vop2 = pd->vop2;

	if (!pd->on) {
		dev_dbg(vop2->dev, "pd%d on\n", ffs(pd->data->id) - 1);
		vop2_wait_power_domain_off(pd);
		VOP_MODULE_SET(vop2, pd->data, pd, 0);
		vop2_wait_power_domain_on(pd);
		pd->on = true;
	}
}

/*
 * Power domain off take effect by vsync.
 */
static void vop2_power_domain_off(struct vop2_power_domain *pd)
{
	struct vop2 *vop2 = pd->vop2;

	dev_dbg(vop2->dev, "pd%d off\n", ffs(pd->data->id) - 1);
	pd->on = false;
	VOP_MODULE_SET(vop2, pd->data, pd, 1);
}

static void vop2_power_domain_get(struct vop2_power_domain *pd)
{
	if (pd->parent)
		vop2_power_domain_get(pd->parent);

	spin_lock(&pd->lock);
	if (pd->ref_count == 0) {
		if (pd->vop2->data->delayed_pd)
			cancel_delayed_work(&pd->power_off_work);
		vop2_power_domain_on(pd);
	}
	pd->ref_count++;
	spin_unlock(&pd->lock);
}

static void vop2_power_domain_put(struct vop2_power_domain *pd)
{
	spin_lock(&pd->lock);

	/*
	 * For a nested power domain(PD_Cluster0 is the parent of PD_CLuster1/2/3)
	 * the parent power domain must be enabled before child power domain
	 * is on.
	 *
	 * So we may met this condition: Cluster0 is not on a activated VP,
	 * but PD_Cluster0 must enabled as one of the child PD_CLUSTER1/2/3 is enabled.
	 * when all child PD is disabled, we want disable the parent
	 * PD(PD_CLUSTER0), but as module CLUSTER0 is not attcthed on a activated VP,
	 * the turn off operation(which is take effect by vsync) will never take effect.
	 * so we will see a "wait pd0 off timeout" log when we turn on PD_CLUSTER0 next time.
	 *
	 * So we have a check here
	 */
	if (pd->ref_count) {
		pd->ref_count--;
		if (pd->ref_count == 0 && vop2_power_domain_can_off_by_vsync(pd)) {
			if (pd->vop2->data->delayed_pd)
				schedule_delayed_work(&pd->power_off_work, msecs_to_jiffies(2500));
			else
				vop2_power_domain_off(pd);
		}
	}

	spin_unlock(&pd->lock);
	if (pd->parent)
		vop2_power_domain_put(pd->parent);
}

static void vop2_power_domain_put_sync(struct vop2_power_domain *pd)
{
	vop2_power_domain_put(pd);
	vop2_wait_power_domain_off(pd);
}

/*
 * Called if the pd ref_count reach 0 after 2.5
 * seconds.
 */
static void vop2_power_domain_off_work(struct work_struct *work)
{
	struct vop2_power_domain *pd;

	pd = container_of(to_delayed_work(work), struct vop2_power_domain, power_off_work);

	spin_lock(&pd->lock);
	if (pd->ref_count == 0)
		vop2_power_domain_off(pd);
	spin_unlock(&pd->lock);
}

/*
 * Don't dynamic turn on/off PD_ESMART at RK3588.
 * (1) There is a design issue for PD_EMSART when attached
 *     on VP1/2/3, we found it will trigger POST_BUF_EMPTY irq at vp0
 *     in splice mode.
 * (2) PD_ESMART will be closed at esmart layers attathed on VPs
 *     config done + FS, but different VP FS time is different, this
 *     maybe lead to PD_ESMART closed at wrong time and display error.
 * (3) PD_ESMART power up maybe have 4 us delay, this will lead to POST_BUF_EMPTY.
 *
 * Don't dynamic turn on/off RK3576 PD_ESMART and PD_CLUSTER.
 * (1) The 4 ESMART win share one PD_ESMART and 2 CLUSTER win share one PD_CLUSTER
 * (2) The 4 ESMART win and 2 CLUSTER win maybe used by different VP
 * (3) But different VP FS time is different, this maybe lead to PD up and down at
       unexpected time.
 */
static bool vop2_ignore_dynamic_control_sub_pd(struct vop2 *vop2, struct vop2_power_domain *pd)
{
	if (vop2->version == VOP_VERSION_RK3588 && pd->data->id == VOP2_PD_ESMART)
		return true;
	else if (vop2->version == VOP_VERSION_RK3576)
		return true;
	else
		return false;
}

static void vop2_win_enable(struct vop2_win *win)
{
	/*
	 * a win such as cursor update by async:
	 * first frame enable win pd, enable win, return without wait vsync
	 * second frame come, but the first frame may still not enabled
	 * in this case, the win pd is turn on by fist frame, so we don't
	 * need get pd again.
	 *
	 * another case:
	 * first frame: disable win, disable pd, return without wait vsync
	 * second frame come very soon, the previous win disable may still not
	 * take effect, but the pd is disable in progress, we should do pd_get
	 * at this situation.
	 *
	 * check the backup register for previous enable operation.
	 */
	if (!VOP_WIN_GET_REG_BAK(win->vop2, win, enable)) {
		if (win->pd) {
			if (vop2_ignore_dynamic_control_sub_pd(win->vop2, win->pd))
				return;

			vop2_power_domain_get(win->pd);
			win->pd->vp_mask |= win->vp_mask;
		}
	}
}

static void vop2_win_multi_area_disable(struct vop2_win *parent)
{
	struct vop2 *vop2 = parent->vop2;
	struct vop2_win *area;
	int i;

	for (i = 0; i < vop2->registered_num_wins; i++) {
		area = &vop2->win[i];
		if (area->parent == parent)
			VOP_WIN_SET(vop2, area, enable, 0);
	}
}

static void vop2_win_disable(struct vop2_win *win, bool skip_splice_win)
{
	struct vop2 *vop2 = win->vop2;
	struct vop2_plane_state *vpstate = to_vop2_plane_state(win->base.state);
	struct vop2_video_port *vp = NULL;
	uint32_t vp_id;

	/* Disable the right splice win */
	if (win->splice_win && !skip_splice_win) {
		vop2_win_disable(win->splice_win, false);
		win->splice_win = NULL;
	}

	if (VOP_WIN_GET_REG_BAK(vop2, win, enable)) {
		VOP_WIN_SET(vop2, win, enable, 0);
		/*
		 * at rk3576 platform, the vp0 extra layer: esmart1/3 can merge from vp1,
		 * at rk3572 platform, the vp0 extra layer: esamrt1/msart1 can merge from vp1,
		 * but the enable bit: port0_extra_alpha_en will take effect immediately,
		 * this will lead to extra layer close failed when config extra layer mst_en=0
		 * and port0_extra_alpha_en=0[this take effect immediately and lead to extra
		 * win less fs], so we set win_port_sel to 0 to avoid extra layer close failed.
		 */
		if (!win->parent && win->vp_mask == BIT(0) && is_extra_layer(vop2, win))
			VOP_CTRL_SET(vop2, win_vp_id[win->phys_id], 0);

		if (win->feature & WIN_FEATURE_CLUSTER_MAIN) {
			struct vop2_win *sub_win;
			int i = 0;

			for (i = 0; i < vop2->registered_num_wins; i++) {
				sub_win = &vop2->win[i];

				if ((sub_win->phys_id == win->phys_id) &&
				    (sub_win->feature & WIN_FEATURE_CLUSTER_SUB))
					VOP_WIN_SET(vop2, sub_win, enable, 0);
			}

			VOP_CLUSTER_SET(vop2, win, enable, 0);
			/*
			 * If disable AFBC when close cluster will lead to VOP iommu
			 * pagefault at rk356x.
			 */
			if (vop2->version != VOP_VERSION_RK3568)
				VOP_CLUSTER_SET(vop2, win, afbc_enable, 0);
		}

		/*
		 * disable all other multi area win if we want disable area0 here
		 */
		if (!win->parent && (win->feature & WIN_FEATURE_MULTI_AREA))
			vop2_win_multi_area_disable(win);

		/* disable post dci */
		if (win->feature & WIN_FEATURE_DCI)
			VOP_CLUSTER_SET(vop2, win, dci_en, 0);

		if (win->pd) {
			if (!vop2_ignore_dynamic_control_sub_pd(vop2, win->pd)) {
				vop2_power_domain_put(win->pd);
				win->pd->vp_mask &= ~win->vp_mask;
			}
		}

		if (!vop2_cluster_sub_window(win) && !vop2_multi_area_sub_window(win)) {
			vp_id = ffs(win->vp_mask) - 1;
			if (vp_id >= ROCKCHIP_MAX_CRTC) {
				DRM_ERROR("%s unsupported vp_id: %d, win->vp_mask:0x%x\n",
					  win->name, vp_id, win->vp_mask);
				return;
			}
			vp = &vop2->vps[vp_id];
			if (vp->reserved_plane_phy_id != ROCKCHIP_VOP2_PHY_ID_INVALID)
				vp->win_cfg_done_bits |= BIT(win->reg_done_bit);

			if (vpstate->cgc_en) {
				vpstate->cgc_en = false;
				VOP_MODULE_SET(vop2, vp, cgc_path_en, 0);
			}
		}
	}

	if (win->left_win && win->splice_mode_right) {
		win->left_win = NULL;
		win->splice_mode_right = false;
	}
}

static inline void vop2_write_lut(struct vop2 *vop2, uint32_t offset, uint32_t v)
{
	writel(v, vop2->lut_res.regs + offset);
}

static inline uint32_t vop2_read_lut(struct vop2 *vop2, uint32_t offset)
{
	return readl(vop2->lut_res.regs + offset);
}

static bool is_linear_10bit_yuv(uint32_t format)
{
	switch (format) {
	case DRM_FORMAT_NV15:
	case DRM_FORMAT_NV20:
	case DRM_FORMAT_NV30:
		return true;
	default:
		return false;
	}
}

static bool is_argb1555_format(uint32_t format)
{
	switch (format) {
	case DRM_FORMAT_ARGB1555:
	case DRM_FORMAT_ABGR1555:
	case DRM_FORMAT_XRGB1555:
	case DRM_FORMAT_XBGR1555:
		return true;
	default:
		return false;
	}
}

static enum vop2_data_format vop2_convert_cluster_format(uint32_t format)
{
	switch (format) {
	case DRM_FORMAT_XRGB2101010:
	case DRM_FORMAT_ARGB2101010:
	case DRM_FORMAT_XBGR2101010:
	case DRM_FORMAT_ABGR2101010:
		return VOP2_FMT_XRGB101010;
	case DRM_FORMAT_XRGB8888:
	case DRM_FORMAT_ARGB8888:
	case DRM_FORMAT_XBGR8888:
	case DRM_FORMAT_ABGR8888:
		return VOP2_FMT_ARGB8888;
	case DRM_FORMAT_RGB888:
	case DRM_FORMAT_BGR888:
		return VOP2_FMT_RGB888_YUV444;
	case DRM_FORMAT_RGB565:
	case DRM_FORMAT_BGR565:
	case DRM_FORMAT_ARGB1555:
	case DRM_FORMAT_ABGR1555:
	case DRM_FORMAT_XRGB1555:
	case DRM_FORMAT_XBGR1555:
		return VOP2_FMT_RGB565;
	case DRM_FORMAT_NV12:
	case DRM_FORMAT_NV21:
	case DRM_FORMAT_YUV420_8BIT:
		return VOP2_FMT_YUV420SP;
	case DRM_FORMAT_NV15:
	case DRM_FORMAT_YUV420_10BIT:
		return VOP2_FMT_YUV420SP_10;
	case DRM_FORMAT_NV16:
	case DRM_FORMAT_NV61:
	case DRM_FORMAT_YUYV:
		return VOP2_FMT_YUV422SP;
	case DRM_FORMAT_NV20:
	case DRM_FORMAT_Y210:
		return VOP2_FMT_YUV422SP_10;
	case DRM_FORMAT_NV24:
	case DRM_FORMAT_NV42:
	case DRM_FORMAT_VUY888:
		return VOP2_FMT_YUV444SP;
	case DRM_FORMAT_NV30:
	case DRM_FORMAT_VUY101010:
		return VOP2_FMT_YUV444SP_10;
	default:
		DRM_ERROR("unsupported format %p4cc\n", &format);
		return -EINVAL;
	}
}

static enum vop2_data_format vop2_convert_format(uint32_t format)
{
	switch (format) {
	case DRM_FORMAT_XRGB2101010:
	case DRM_FORMAT_ARGB2101010:
	case DRM_FORMAT_XBGR2101010:
	case DRM_FORMAT_ABGR2101010:
		return VOP2_FMT_XRGB101010;
	case DRM_FORMAT_XRGB8888:
	case DRM_FORMAT_ARGB8888:
	case DRM_FORMAT_XBGR8888:
	case DRM_FORMAT_ABGR8888:
		return VOP2_FMT_ARGB8888;
	case DRM_FORMAT_RGB888:
	case DRM_FORMAT_BGR888:
		return VOP2_FMT_RGB888_YUV444;
	case DRM_FORMAT_RGB565:
	case DRM_FORMAT_BGR565:
	case DRM_FORMAT_ARGB1555:
	case DRM_FORMAT_ABGR1555:
	case DRM_FORMAT_XRGB1555:
	case DRM_FORMAT_XBGR1555:
		return VOP2_FMT_RGB565;
	case DRM_FORMAT_NV12:
	case DRM_FORMAT_NV21:
	case DRM_FORMAT_YUV420_8BIT:
		return VOP2_FMT_YUV420SP;
	case DRM_FORMAT_NV15:
	case DRM_FORMAT_YUV420_10BIT:
		return VOP2_FMT_YUV420SP_10;
	case DRM_FORMAT_NV16:
	case DRM_FORMAT_NV61:
		return VOP2_FMT_YUV422SP;
	case DRM_FORMAT_NV20:
	case DRM_FORMAT_Y210:
		return VOP2_FMT_YUV422SP_10;
	case DRM_FORMAT_NV24:
	case DRM_FORMAT_NV42:
	case DRM_FORMAT_VUY888:
		return VOP2_FMT_YUV444SP;
	case DRM_FORMAT_NV30:
	case DRM_FORMAT_VUY101010:
		return VOP2_FMT_YUV444SP_10;
	case DRM_FORMAT_YUYV:
	case DRM_FORMAT_YVYU:
		return VOP2_FMT_VYUY422;
	case DRM_FORMAT_VYUY:
	case DRM_FORMAT_UYVY:
		return VOP2_FMT_YUYV422;
	default:
		DRM_ERROR("unsupported format %p4cc\n", &format);
		return -EINVAL;
	}
}

static enum vop2_afbc_format vop2_convert_afbc_format(uint32_t format)
{
	switch (format) {
	case DRM_FORMAT_XRGB2101010:
	case DRM_FORMAT_ARGB2101010:
	case DRM_FORMAT_XBGR2101010:
	case DRM_FORMAT_ABGR2101010:
	case DRM_FORMAT_VUY101010:
		return VOP2_AFBC_FMT_ARGB2101010_YUV444_10BIT;
	case DRM_FORMAT_XRGB8888:
	case DRM_FORMAT_ARGB8888:
	case DRM_FORMAT_XBGR8888:
	case DRM_FORMAT_ABGR8888:
		return VOP2_AFBC_FMT_ARGB8888;
	case DRM_FORMAT_RGB888:
	case DRM_FORMAT_BGR888:
	case DRM_FORMAT_VUY888:
		return VOP2_AFBC_FMT_RGB888_YUV444;
	case DRM_FORMAT_RGB565:
	case DRM_FORMAT_BGR565:
		return VOP2_AFBC_FMT_RGB565;
	case DRM_FORMAT_YUV420_8BIT:
		return VOP2_AFBC_FMT_YUV420;
	case DRM_FORMAT_YUV420_10BIT:
		return VOP2_AFBC_FMT_YUV420_10BIT;
	case DRM_FORMAT_YVYU:
	case DRM_FORMAT_YUYV:
	case DRM_FORMAT_VYUY:
	case DRM_FORMAT_UYVY:
		return VOP2_AFBC_FMT_YUV422;
	case DRM_FORMAT_Y210:
		return VOP2_AFBC_FMT_YUV422_10BIT;

		/* either of the below should not be reachable */
	default:
		DRM_WARN_ONCE("unsupported AFBC format %p4cc\n", &format);
		return VOP2_AFBC_FMT_INVALID;
	}
}

static enum vop2_tiled_format vop2_convert_tiled_format(uint32_t format)
{
	switch (format) {
	case DRM_FORMAT_NV12:
	case DRM_FORMAT_NV21:
		return VOP2_TILED_8X8_FMT_YUV420SP;
	case DRM_FORMAT_NV16:
	case DRM_FORMAT_NV61:
		return VOP2_TILED_8X8_FMT_YUV422SP;
	case DRM_FORMAT_NV24:
	case DRM_FORMAT_NV42:
		return VOP2_TILED_8X8_FMT_YUV444SP;
	case DRM_FORMAT_NV15:
		return VOP2_TILED_8X8_FMT_YUV420SP_10;
	case DRM_FORMAT_NV20:
		return VOP2_TILED_8X8_FMT_YUV422SP_10;
	case DRM_FORMAT_NV30:
		return VOP2_TILED_8X8_FMT_YUV444SP_10;
	default:
		DRM_WARN_ONCE("unsupported tiled format %p4cc\n", &format);
		return VOP2_TILED_FMT_INVALID;
	}
}

static enum vop3_tiled_format vop3_convert_tiled_format(uint32_t format, uint32_t tile_mode)
{
	switch (format) {
	case DRM_FORMAT_NV12:
	case DRM_FORMAT_NV21:
		return tile_mode == ROCKCHIP_TILED_BLOCK_SIZE_8x8 ?
				VOP3_TILED_8X8_FMT_YUV420SP : VOP3_TILED_4X4_FMT_YUV420SP;
	case DRM_FORMAT_NV16:
	case DRM_FORMAT_NV61:
		return tile_mode == ROCKCHIP_TILED_BLOCK_SIZE_8x8 ?
				VOP3_TILED_8X8_FMT_YUV422SP : VOP3_TILED_4X4_FMT_YUV422SP;
	case DRM_FORMAT_NV24:
	case DRM_FORMAT_NV42:
		return tile_mode == ROCKCHIP_TILED_BLOCK_SIZE_8x8 ?
				VOP3_TILED_8X8_FMT_YUV444SP : VOP3_TILED_4X4_FMT_YUV444SP;
	case DRM_FORMAT_NV15:
		return tile_mode == ROCKCHIP_TILED_BLOCK_SIZE_8x8 ?
				VOP3_TILED_8X8_FMT_YUV420SP_10 : VOP3_TILED_4X4_FMT_YUV420SP_10;
	case DRM_FORMAT_NV20:
		return tile_mode == ROCKCHIP_TILED_BLOCK_SIZE_8x8 ?
				VOP3_TILED_8X8_FMT_YUV422SP_10 : VOP3_TILED_4X4_FMT_YUV422SP_10;
	case DRM_FORMAT_NV30:
		return tile_mode == ROCKCHIP_TILED_BLOCK_SIZE_8x8 ?
				VOP3_TILED_8X8_FMT_YUV444SP_10 : VOP3_TILED_4X4_FMT_YUV444SP_10;
	default:
		DRM_WARN_ONCE("unsupported tiled format %p4cc\n", &format);
		return VOP3_TILED_FMT_INVALID;
	}
}

static enum vop2_wb_format vop2_convert_wb_format(uint32_t format)
{
	switch (format) {
	case DRM_FORMAT_ARGB8888:
		return VOP2_WB_ARGB8888;
	case DRM_FORMAT_RGB888:
	case DRM_FORMAT_BGR888:
		return VOP2_WB_RGB888;
	case DRM_FORMAT_RGB565:
		return VOP2_WB_RGB565;
	case DRM_FORMAT_NV12:
		return VOP2_WB_YUV420SP;
	default:
		DRM_ERROR("unsupported wb format %p4cc\n", &format);
		return VOP2_WB_INVALID;
	}
}

static bool vop2_wb_format_supported(struct vop2 *vop2, u32 format)
{
	const struct vop2_wb_data *wb = vop2->data->wb;
	int i;

	for (i = 0; i < wb->nformats; i++)
		if (wb->formats[i] == format)
			return true;
	return false;
}

static void vop2_set_system_status(struct vop2 *vop2, bool is_enabled)
{
	unsigned int nports = hweight8(vop2->active_display_mask);

	/* DMC */
	if (is_enabled) {
		if (nports == 2)
			rockchip_set_system_status(SYS_STATUS_MULTIVP);
		else if (nports == 1)
			rockchip_set_system_status(SYS_STATUS_SINGLEVP);
	} else {
		if (nports == 0)
			rockchip_clear_system_status(SYS_STATUS_SINGLEVP);
		else if (nports == 1)
			rockchip_clear_system_status(SYS_STATUS_MULTIVP);
	}

	/* VOP aclk auto CS */
	if (nports >= 2)
		rockchip_csu_disable(vop2->csu_aclk);
	else
		rockchip_csu_enable(vop2->csu_aclk);
}

static bool vop2_win_rb_swap(uint32_t format)
{
	switch (format) {
	case DRM_FORMAT_XBGR2101010:
	case DRM_FORMAT_ABGR2101010:
	case DRM_FORMAT_XBGR8888:
	case DRM_FORMAT_ABGR8888:
	case DRM_FORMAT_BGR888:
	case DRM_FORMAT_BGR565:
	case DRM_FORMAT_XBGR1555:
	case DRM_FORMAT_ABGR1555:
		return true;
	default:
		return false;
	}
}

static bool vop2_afbc_rb_swap(uint32_t format)
{
	switch (format) {
	case DRM_FORMAT_NV24:
	case DRM_FORMAT_NV30:
	case DRM_FORMAT_VUY888:
	case DRM_FORMAT_VUY101010:
		return true;
	default:
		return false;
	}
}

static bool vop2_afbc_uv_swap(uint32_t format)
{
	switch (format) {
	case DRM_FORMAT_NV12:
	case DRM_FORMAT_NV16:
	case DRM_FORMAT_YUYV:
	case DRM_FORMAT_Y210:
	case DRM_FORMAT_YUV420_8BIT:
	case DRM_FORMAT_YUV420_10BIT:
		return true;
	default:
		return false;
	}
}

static bool vop2_win_uv_swap(uint32_t format)
{
	switch (format) {
	case DRM_FORMAT_NV12:
	case DRM_FORMAT_NV16:
	case DRM_FORMAT_NV24:
	case DRM_FORMAT_NV15:
	case DRM_FORMAT_NV20:
	case DRM_FORMAT_NV30:
	case DRM_FORMAT_YUYV:
	case DRM_FORMAT_UYVY:
		return true;
	default:
		return false;
	}
}

static bool vop2_win_dither_up(uint32_t format)
{
	switch (format) {
	case DRM_FORMAT_BGR565:
	case DRM_FORMAT_RGB565:
	case DRM_FORMAT_ARGB1555:
	case DRM_FORMAT_ABGR1555:
	case DRM_FORMAT_XRGB1555:
	case DRM_FORMAT_XBGR1555:
		return true;
	default:
		return false;
	}
}

static bool vop2_output_uv_swap(struct rockchip_crtc_state *vcstate)
{
	u32 bus_format = vcstate->bus_format;
	u32 output_mode = vcstate->output_mode;
	u32 output_if = vcstate->output_if;

	/*
	 * FIXME:
	 *
	 * There is no media type for YUV444 output,
	 * so when out_mode is AAAA or P888, assume output is YUV444 on
	 * yuv format.
	 *
	 * From H/W testing, YUV444 mode need a rb swap except eDP.
	 */
	if (bus_format == MEDIA_BUS_FMT_YVYU8_1X16 ||
	    bus_format == MEDIA_BUS_FMT_VYUY8_1X16 ||
	    bus_format == MEDIA_BUS_FMT_YVYU8_2X8 ||
	    bus_format == MEDIA_BUS_FMT_VYUY8_2X8 ||
	    ((bus_format == MEDIA_BUS_FMT_YUV8_1X24 ||
	      bus_format == MEDIA_BUS_FMT_YUV10_1X30) &&
	     (output_mode == ROCKCHIP_OUT_MODE_AAAA ||
	      output_mode == ROCKCHIP_OUT_MODE_P888) &&
	     !output_if_is_edp(output_if)))
		return true;
	else
		return false;
}

static bool vop2_output_rg_swap(struct rockchip_crtc_state *vcstate)
{
	u32 bus_format = vcstate->bus_format;

	if (bus_format == MEDIA_BUS_FMT_YUV8_1X24 ||
	    bus_format == MEDIA_BUS_FMT_YUV10_1X30)
		return true;

	return false;
}

static bool vop2_output_rb_swap(struct rockchip_crtc_state *vcstate)
{
	u32 bus_format = vcstate->bus_format;

	/*
	 * The default component order of serial rgb3x8 formats
	 * is BGR. So it is needed to enable RB swap.
	 */
	if (bus_format == MEDIA_BUS_FMT_BGR888_1X24 ||
	    bus_format == MEDIA_BUS_FMT_RGB888_3X8 ||
	    bus_format == MEDIA_BUS_FMT_RGB888_DUMMY_4X8)
		return true;
	else
		return false;
}

static bool vop2_output_yc_swap(uint32_t bus_format)
{
	switch (bus_format) {
	case MEDIA_BUS_FMT_YUYV8_1X16:
	case MEDIA_BUS_FMT_YVYU8_1X16:
	case MEDIA_BUS_FMT_YUYV8_2X8:
	case MEDIA_BUS_FMT_YVYU8_2X8:
		return true;
	default:
		return false;
	}
}

static bool is_yuv_output(uint32_t bus_format)
{
	switch (bus_format) {
	case MEDIA_BUS_FMT_YUV8_1X24:
	case MEDIA_BUS_FMT_YUV10_1X30:
	case MEDIA_BUS_FMT_YUYV10_1X20:
	case MEDIA_BUS_FMT_UYYVYY8_0_5X24:
	case MEDIA_BUS_FMT_UYYVYY10_0_5X30:
	case MEDIA_BUS_FMT_YUYV8_2X8:
	case MEDIA_BUS_FMT_YVYU8_2X8:
	case MEDIA_BUS_FMT_UYVY8_2X8:
	case MEDIA_BUS_FMT_VYUY8_2X8:
	case MEDIA_BUS_FMT_YUYV8_1X16:
	case MEDIA_BUS_FMT_YVYU8_1X16:
	case MEDIA_BUS_FMT_UYVY8_1X16:
	case MEDIA_BUS_FMT_VYUY8_1X16:
		return true;
	default:
		return false;
	}
}

static bool is_alpha_support(uint32_t format)
{
	switch (format) {
	case DRM_FORMAT_ARGB2101010:
	case DRM_FORMAT_ABGR2101010:
	case DRM_FORMAT_ARGB8888:
	case DRM_FORMAT_ABGR8888:
	case DRM_FORMAT_ARGB1555:
	case DRM_FORMAT_ABGR1555:
		return true;
	default:
		return false;
	}
}

static inline bool rockchip_afbc(struct drm_plane *plane, u64 modifier)
{
	return rockchip_drm_is_afbc(plane, modifier);
}

static inline bool rockchip_tiled(struct drm_plane *plane, u64 modifier)
{
	int i;

	if (modifier == DRM_FORMAT_MOD_LINEAR)
		return false;

	if (!IS_ROCKCHIP_TILED_MOD(modifier))
		return false;

	for (i = 0 ; i < plane->modifier_count; i++)
		if (plane->modifiers[i] == modifier)
			break;

	return (i < plane->modifier_count) ? true : false;
}

static inline bool rockchip_rfbc(struct drm_plane *plane, u64 modifier)
{
	return rockchip_drm_is_rfbc(plane, modifier);
}

static bool rockchip_vop2_mod_supported(struct drm_plane *plane, u32 format, u64 modifier)
{
	struct vop2_win *win = to_vop2_win(plane);
	struct vop2 *vop2 = win->vop2;

	if (modifier == DRM_FORMAT_MOD_INVALID)
		return false;

	if (vop2->version == VOP_VERSION_RK3568) {
		if (vop2_cluster_window(win)) {
			if (modifier == DRM_FORMAT_MOD_LINEAR) {
				drm_dbg_kms(vop2,
					    "Cluster window only supports format with afbc\n");
				return false;
			}
		}
	}

	if (format == DRM_FORMAT_XRGB2101010 || format == DRM_FORMAT_XBGR2101010) {
		if (vop2->version == VOP_VERSION_RK3588) {
			if (!rockchip_afbc(plane, modifier)) {
				drm_dbg_kms(vop2, "Only support 32 bpp format with afbc\n");
				return false;
			}
		}
	}

	if (format == DRM_FORMAT_Y210 &&
	    !rockchip_afbc(plane, modifier) && !rockchip_rfbc(plane, modifier)) {
		drm_dbg_kms(vop2, "Only support Y210 format with fbc\n");
		return false;
	}

	if (modifier == DRM_FORMAT_MOD_LINEAR)
		return true;

	if (!rockchip_afbc(plane, modifier) &&
	    !rockchip_rfbc(plane, modifier) &&
	    !rockchip_tiled(plane, modifier)) {
		drm_dbg_kms(vop2->drm_dev, "%s unsupported format modifier 0x%llx\n", plane->name,
			    modifier);

		return false;
	}

	return vop2_convert_afbc_format(format) >= 0 ||
	       vop2_convert_tiled_format(format) >= 0 ||
	       vop3_convert_tiled_format(format, 0) >= 0;
}

static inline bool vop2_multi_area_window(struct vop2_win *win)
{
	return (win->feature & WIN_FEATURE_MULTI_AREA);
}

static inline bool vop2_multi_area_sub_window(struct vop2_win *win)
{
	return (win->parent && (win->feature & WIN_FEATURE_MULTI_AREA));
}

static inline bool vop2_cluster_window(struct vop2_win *win)
{
	return (win->feature & (WIN_FEATURE_CLUSTER_MAIN | WIN_FEATURE_CLUSTER_SUB));
}

static inline bool vop2_cluster_sub_window(struct vop2_win *win)
{
	return (win->feature & WIN_FEATURE_CLUSTER_SUB);
}

static inline bool vop2_cursor_window(struct vop2_win *win)
{
	return (win->feature & WIN_FEATURE_HW_CURSOR);
}

static inline bool vop2_msmart_window(struct vop2_win *win)
{
	return (win->feature & WIN_FEATURE_MSMART);
}

static inline bool vop2_sub_window(struct vop2_win *win)
{
	return vop2_cluster_sub_window(win) || vop2_multi_area_sub_window(win);
}

static inline bool vop2_has_feature(struct vop2 *vop2, uint64_t feature)
{
	return (vop2->data->feature & feature);
}

static bool vop2_supported_argb1555(struct vop2 *vop2, struct vop2_win *win)
{
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_win_data *win_data = &vop2_data->win[win->win_id];
	const u32 *format = win_data->formats;
	int i;

	for (i = 0; i < win_data->nformats; i++) {
		if ((format[i] == DRM_FORMAT_ARGB1555) || (format[i] == DRM_FORMAT_ABGR1555))
			return true;
	}
	return false;
}

static bool rk3572_afbc_full_mode(struct vop2 *vop2, struct vop2_plane_state *vpstate)
{
	struct drm_framebuffer *fb = vpstate->base.fb;

	if (vop2->version < VOP_VERSION_RK3572)
		return false;

	switch (fb->format->format) {
	case DRM_FORMAT_YUV420_8BIT:
	case DRM_FORMAT_YUV420_10BIT:
	case DRM_FORMAT_YUYV:
	case DRM_FORMAT_Y210:
		return true;
	default:
		return false;
	}
}

/*
 * rk356x/rk3588/rk3528:
 * 0: Full mode, 16 lines for one tail
 * 1: half block mode
 *
 * rk3576:
 * 0: 4 line per tail line for rfbc[64x4]
 * 1: 8 line per tail line for afbc[32x8]
 */
static int vop2_afbc_half_block_enable(struct vop2 *vop2, struct vop2_plane_state *vpstate)
{
	struct drm_framebuffer *fb = vpstate->base.fb;

	if (vpstate->rotate_270_en || vpstate->rotate_90_en ||
	    IS_ROCKCHIP_RFBC_MOD(fb->modifier) ||
	    rk3572_afbc_full_mode(vop2, vpstate))
		return 0;
	else
		return 1;
}

/*
 * @xoffset: the src x offset of the right win in splice mode, other wise it
 * must be zero.
 */
static uint32_t vop2_afbc_transform_offset(struct vop2 *vop2, struct vop2_plane_state *vpstate, int xoffset)
{
	struct drm_rect *src = &vpstate->src;
	struct drm_framebuffer *fb = vpstate->base.fb;
	uint32_t bpp = rockchip_drm_get_bpp(fb->format);
	uint32_t vir_width = (fb->pitches[0] << 3) / (bpp ? bpp : 1);
	uint32_t width = drm_rect_width(src) >> 16;
	uint32_t height = drm_rect_height(src) >> 16;
	uint32_t act_xoffset = src->x1 >> 16;
	uint32_t act_yoffset = src->y1 >> 16;
	uint32_t align16_crop = 0;
	uint32_t align64_crop = 0;
	uint32_t height_tmp = 0;
	uint32_t transform_tmp = 0;
	uint8_t transform_xoffset = 0;
	uint8_t transform_yoffset = 0;
	uint8_t top_crop = 0;
	uint8_t top_crop_line_num = 0;
	uint8_t bottom_crop_line_num = 0;

	if (is_vop3(vop2) && vop2->version != VOP_VERSION_RK3528) {
		uint32_t vir_height = fb->height;
		u8 block_w, block_h;

		if (IS_ROCKCHIP_RFBC_MOD(fb->modifier)) {
			block_w = 64;
			block_h = 4;
		} else if (fb->modifier & AFBC_FORMAT_MOD_BLOCK_SIZE_32x8) {
			block_w = 32;
			block_h = 8;
		} else {
			block_w = 16;
			block_h = 16;
		}
		if (!IS_ALIGNED(vir_height, block_h)) {
			DRM_WARN("FBC fb vir height[%d] should aligned as block height[%d]", vir_height, block_h);
			vir_height = ALIGN(vir_height, block_h);
		}

		if (vpstate->xmirror_en) {
			transform_tmp = ALIGN(act_xoffset + width, block_w);
			transform_xoffset = transform_tmp - act_xoffset - width;
		} else {
			transform_xoffset = act_xoffset % block_w;
		}

		if (vpstate->afbc_half_block_en)
			block_h /= 2;

		if (vpstate->ymirror_en) {
			transform_tmp = vir_height - act_yoffset - height;
			transform_yoffset = transform_tmp % block_h;
		} else {
			transform_yoffset = act_yoffset % block_h;
		}

		return (transform_xoffset & 0x3f) | ((transform_yoffset & 0x3f) << 16);
	}

	act_xoffset += xoffset;
	/* 16 pixel align */
	if (height & 0xf)
		align16_crop = 16 - (height & 0xf);

	height_tmp = height + align16_crop;

	/* 64 pixel align */
	if (height_tmp & 0x3f)
		align64_crop = 64 - (height_tmp & 0x3f);

	top_crop_line_num = top_crop << 2;
	if (top_crop == 0)
		bottom_crop_line_num = align16_crop + align64_crop;
	else if (top_crop == 1)
		bottom_crop_line_num = align16_crop + align64_crop + 12;
	else if (top_crop == 2)
		bottom_crop_line_num = align16_crop + align64_crop + 8;

	if (vpstate->xmirror_en) {
		if (vpstate->ymirror_en) {
			if (vpstate->afbc_half_block_en) {
				transform_tmp = act_xoffset + width;
				transform_xoffset = 16 - (transform_tmp & 0xf);
				transform_tmp = bottom_crop_line_num - act_yoffset;
				transform_yoffset = transform_tmp & 0x7;
			} else { //FULL MODEL
				transform_tmp = act_xoffset + width;
				transform_xoffset = 16 - (transform_tmp & 0xf);
				transform_tmp = bottom_crop_line_num - act_yoffset;
				transform_yoffset = (transform_tmp & 0xf);
			}
		} else if (vpstate->rotate_90_en) {
			transform_tmp = bottom_crop_line_num - act_yoffset;
			transform_xoffset = transform_tmp & 0xf;
			transform_tmp = vir_width - width - act_xoffset;
			transform_yoffset = transform_tmp & 0xf;
		} else if (vpstate->rotate_270_en) {
			transform_tmp = top_crop_line_num + act_yoffset;
			transform_xoffset = transform_tmp & 0xf;
			transform_tmp = act_xoffset;
			transform_yoffset = transform_tmp & 0xf;

		} else { //xmir
			if (vpstate->afbc_half_block_en) {
				transform_tmp = act_xoffset + width;
				transform_xoffset = 16 - (transform_tmp & 0xf);
				transform_tmp = top_crop_line_num + act_yoffset;
				transform_yoffset = transform_tmp & 0x7;
			} else {
				transform_tmp = act_xoffset + width;
				transform_xoffset = 16 - (transform_tmp & 0xf);
				transform_tmp = top_crop_line_num + act_yoffset;
				transform_yoffset = transform_tmp & 0xf;
			}
		}
	} else if (vpstate->ymirror_en) {
		if (vpstate->afbc_half_block_en) {
			transform_tmp = act_xoffset;
			transform_xoffset = transform_tmp & 0xf;
			transform_tmp = bottom_crop_line_num - act_yoffset;
			transform_yoffset = transform_tmp & 0x7;
		} else { //full_mode
			transform_tmp = act_xoffset;
			transform_xoffset = transform_tmp & 0xf;
			transform_tmp = bottom_crop_line_num - act_yoffset;
			transform_yoffset = transform_tmp & 0xf;
		}
	} else if (vpstate->rotate_90_en) {
		transform_tmp = bottom_crop_line_num - act_yoffset;
		transform_xoffset = transform_tmp & 0xf;
		transform_tmp = act_xoffset;
		transform_yoffset = transform_tmp & 0xf;
	} else if (vpstate->rotate_270_en) {
		transform_tmp = top_crop_line_num + act_yoffset;
		transform_xoffset = transform_tmp & 0xf;
		transform_tmp = vir_width - width - act_xoffset;
		transform_yoffset = transform_tmp & 0xf;
	} else { //normal
		if (vpstate->afbc_half_block_en) {
			transform_tmp = act_xoffset;
			transform_xoffset = transform_tmp & 0xf;
			transform_tmp = top_crop_line_num + act_yoffset;
			transform_yoffset = transform_tmp & 0x7;
		} else { //full_mode
			transform_tmp = act_xoffset;
			transform_xoffset = transform_tmp & 0xf;
			transform_tmp = top_crop_line_num + act_yoffset;
			transform_yoffset = transform_tmp & 0xf;
		}
	}

	return (transform_xoffset & 0xf) | ((transform_yoffset & 0xf) << 16);
}

static uint32_t vop2_tile_transform_offset(struct vop2_plane_state *vpstate, uint8_t tiled_en)
{
	struct drm_rect *src = &vpstate->src;
	uint32_t act_xoffset = src->x1 >> 16;
	uint32_t act_yoffset = src->y1 >> 16;
	uint8_t transform_xoffset = 0;
	uint8_t transform_yoffset = 0;
	uint32_t tile_size = 1;

	if (tiled_en == 0)
		return 0;

	tile_size = tiled_en == ROCKCHIP_TILED_BLOCK_SIZE_8x8 ? 8 : 4;
	transform_xoffset = act_xoffset & (tile_size - 1);
	transform_yoffset = act_yoffset & (tile_size - 1);

	return (transform_xoffset & 0xf) | ((transform_yoffset & 0xf) << 16);
}

/*
 * A Cluster window has 2048 x 16 line buffer, which can
 * works at 2048 x 16(Full) or 4096 x 8 (Half) mode.
 * for Cluster_lb_mode register:
 * 0: half mode, for plane input width range 2048 ~ 4096
 * 1: half mode, for cluster work at 2 * 2048 plane mode
 * 2: half mode, for rotate_90/270 mode
 *
 */
static int vop2_get_cluster_lb_mode(struct vop2_win *win, struct vop2_plane_state *vpstate)
{
	if (vpstate->rotate_270_en || vpstate->rotate_90_en)
		return 2;
	else if (win->feature & WIN_FEATURE_CLUSTER_SUB)
		return 1;
	else
		return 0;
}

/*
 * bli_sd_factor = (src - 1) / (dst - 1) << 12;
 * avg_sd_factor:
 * bli_su_factor:
 * bic_su_factor:
 * = (src - 1) / (dst - 1) << 16;
 *
 * ygt2 enable: dst get one line from two line of the src
 * ygt4 enable: dst get one line from four line of the src.
 *
 */
#define VOP2_BILI_SCL_DN(src, dst)	((((src) - 1) << 12) / ((dst) - 1))
#define VOP2_AVG_SCL_DN(src, dst)	(((dst) << 17) / (2 * (src) - 1))
#define VOP2_COMMON_SCL(src, dst)	((((src) - 1) << 16) / ((dst) - 1))

#define VOP2_BILI_SCL_FAC_CHECK(src, dst, fac)	 \
				(((fac) * ((dst) - 1) >> 12) < ((src) - 1))
#define VOP2_COMMON_SCL_FAC_CHECK(src, dst, fac) \
				(((fac) * ((dst) - 1) >> 16) < ((src) - 1))

static uint16_t vop2_scale_factor(enum scale_mode mode,
				  int32_t filter_mode,
				  uint32_t src, uint32_t dst)
{
	uint32_t fac = 0;
	int i = 0;

	if (mode == SCALE_NONE)
		return 0;

	/* A workaround to avoid (src - 1) causing unsigned underflow to 0xFFFFFFFF */
	if (src == 0)
		src = 1;
	/* A workaround to avoid zero div. */
	if (dst < 2)
		dst = 2;

	if (mode == SCALE_DOWN) {
		if (filter_mode == VOP2_SCALE_DOWN_AVG) {
			fac = VOP2_AVG_SCL_DN(src, dst);
		} else {
			fac = VOP2_BILI_SCL_DN(src, dst);
			for (i = 0; i < 100; i++) {
				if (VOP2_BILI_SCL_FAC_CHECK(src, dst, fac))
					break;
				fac -= 1;
				DRM_DEBUG("down fac cali: src:%d, dst:%d, fac:0x%x\n", src, dst, fac);
			}
		}
	} else {
		fac = VOP2_COMMON_SCL(src, dst);
		for (i = 0; i < 100; i++) {
			if (VOP2_COMMON_SCL_FAC_CHECK(src, dst, fac))
				break;
			fac -= 1;
			DRM_DEBUG("up fac cali:  src:%d, dst:%d, fac:0x%x\n", src, dst, fac);
		}
	}

	return fac;
}

static uint32_t rk3538_zme_scl_coe_sel(uint32_t src, uint32_t dst)
{
	uint32_t scale_fac = dst * 1000 / src;

	if (dst < src) {
		if (scale_fac >= 833)
			return 4;
		else if (scale_fac >= 700)
			return 5;
		else if (scale_fac >= 500)
			return 6;
		else if (scale_fac >= 330)
			return 7;
		else if (scale_fac >= 250)
			return 8;
		else
			return 9;
	} else if (dst > src) {
		if (scale_fac >= 2667)
			return 0;
		else if (scale_fac >= 2000)
			return 1;
		else if (scale_fac >= 1500)
			return 2;
		else
			return 3;
	} else {
		return 0;
	}
}

static void vop2_setup_scale(struct vop2 *vop2, struct vop2_win *win,
			     uint32_t src_w, uint32_t src_h, uint32_t dst_w,
			     uint32_t dst_h, struct drm_plane_state *pstate)
{
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_win_data *win_data = &vop2_data->win[win->win_id];
	struct vop2_plane_state *vpstate = to_vop2_plane_state(pstate);
	struct drm_framebuffer *fb = pstate->fb;
	struct drm_crtc *crtc = pstate->crtc;
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	uint32_t pixel_format = fb->format->format;
	const struct drm_format_info *info = drm_format_info(pixel_format);
	struct drm_display_mode *mode = &crtc->state->adjusted_mode;
	uint8_t hsub = info->hsub;
	uint8_t vsub = info->vsub;
	uint16_t cbcr_src_w = src_w / hsub;
	uint16_t cbcr_src_h = src_h / vsub;
	uint16_t yrgb_hor_scl_mode, yrgb_ver_scl_mode;
	uint16_t cbcr_hor_scl_mode, cbcr_ver_scl_mode;
	uint16_t hsu_filter_mode, hsd_filter_mode, vsu_filter_mode, vsd_filter_mode;
	uint16_t hscl_filter_mode, vscl_filter_mode;
	uint8_t xgt2 = 0, xgt4 = 0;
	uint8_t ygt2 = 0, ygt4 = 0;
	uint32_t val, zme_coe_sel;

	if (!win->regs->scl)
		return;

	if (pstate->scaling_filter == DRM_SCALING_FILTER_NEAREST_NEIGHBOR) {
		hsu_filter_mode = VOP2_SCALE_UP_NRST_NBOR;
		hsd_filter_mode = VOP2_SCALE_DOWN_NRST_NBOR;
		vsu_filter_mode = VOP2_SCALE_UP_NRST_NBOR;
		vsd_filter_mode = VOP2_SCALE_DOWN_NRST_NBOR;
	} else {
		hsu_filter_mode = win_data->hsu_filter_mode;
		hsd_filter_mode = win_data->hsd_filter_mode;
		vsu_filter_mode = win_data->vsu_filter_mode;
		vsd_filter_mode = win_data->vsd_filter_mode;
	}

	if (is_vop3(vop2)) {
		if (vop2_cluster_window(win) &&
		    (vop2->version == VOP_VERSION_RK3538 ||
		     vop2->version == VOP_VERSION_RK3576)) {
			if (src_w >= (8 * dst_w)) {
				xgt4 = 1;
				src_w >>= 2;
			} else if (src_w >= (4 * dst_w)) {
				xgt2 = 1;
				src_w >>= 1;
			}
		} else {
			if (src_w >= (4 * dst_w)) {
				xgt4 = 1;
				src_w >>= 2;
			} else if (src_w >= (2 * dst_w)) {
				xgt2 = 1;
				src_w >>= 1;
			}
		}
	}

	/**
	 * The rk3528 is processed as 2 pixel/cycle,
	 * so ygt2/ygt4 needs to be triggered in advance to improve performance
	 * when src_w is bigger than 1920.
	 * dst_h / src_h is at [1, 0.65)     ygt2=0; ygt4=0;
	 * dst_h / src_h is at [0.65, 0.35)  ygt2=1; ygt4=0;
	 * dst_h / src_h is at [0.35, 0)     ygt2=0; ygt4=1;
	 */
	if (vop2->version == VOP_VERSION_RK3528 && src_w > 1920) {
		/* rk3528 does not support avg, so no need to consider ygt at avg filter mode here */
		if (src_h >= (100 * dst_h / 35)) {
			ygt4 = 1;
			src_h >>= 2;
		} else if ((src_h >= 100 * dst_h / 65) && (src_h < 100 * dst_h / 35)) {
			ygt2 = 1;
			src_h >>= 1;
		}
	} else {
		if (vsd_filter_mode == VOP2_SCALE_DOWN_ZME) {
			if (dst_h < mode->hdisplay >> 1) {
				if (src_h >= (6 * dst_h)) {
					ygt4 = 1;
					src_h >>= 2;
				} else if (src_h >= (3 * dst_h)) {
					ygt2 = 1;
					src_h >>= 1;
				}
			} else {
				if (src_h >= (8 * dst_h)) {
					ygt4 = 1;
					src_h >>= 2;
				} else if (src_h >= (4 * dst_h)) {
					ygt2 = 1;
					src_h >>= 1;
				}
			}
		} else if (vsd_filter_mode != VOP2_SCALE_DOWN_AVG) {
			/* avg vsd filter mode can't support ygt */
			if (src_h >= (4 * dst_h)) {
				ygt4 = 1;
				src_h >>= 2;
			} else if (src_h >= (2 * dst_h)) {
				ygt2 = 1;
				src_h >>= 1;
			}
		}
	}

	yrgb_hor_scl_mode = scl_get_scl_mode(src_w, dst_w);
	yrgb_ver_scl_mode = scl_get_scl_mode(src_h, dst_h);

	if (yrgb_hor_scl_mode == SCALE_DOWN || yrgb_ver_scl_mode == SCALE_DOWN)
		vp->has_scale_down_layer = true;

	if (yrgb_hor_scl_mode == SCALE_UP)
		hscl_filter_mode = hsu_filter_mode;
	else
		hscl_filter_mode = hsd_filter_mode;

	if (yrgb_ver_scl_mode == SCALE_UP)
		vscl_filter_mode = vsu_filter_mode;
	else
		vscl_filter_mode = vsd_filter_mode;

	/*
	 * RK3568 VOP Esmart/Smart dsp_w should be even pixel
	 * at scale down mode
	 */
	if (!(win->feature & WIN_FEATURE_AFBDC) && !is_vop3(vop2)) {
		if ((yrgb_hor_scl_mode == SCALE_DOWN) && (dst_w & 0x1)) {
			dev_dbg(vop2->dev, "%s dst_w[%d] should align as 2 pixel\n", win->name, dst_w);
			dst_w += 1;
		}
	}

	val = vop2_scale_factor(yrgb_hor_scl_mode, hscl_filter_mode, src_w, dst_w);
	VOP_SCL_SET(vop2, win, scale_yrgb_x, val);
	val = vop2_scale_factor(yrgb_ver_scl_mode, vscl_filter_mode, src_h, dst_h);
	VOP_SCL_SET(vop2, win, scale_yrgb_y, val);

	if (is_vop3(vop2)) {
		bool xgt_en = false, xavg_en = false;

		if (win_data->hsd_pre_filter_mode == VOP3_PRE_SCALE_DOWN_AVG)
			xavg_en = xgt2 || xgt4;
		else
			xgt_en = xgt2 || xgt4;

		if (vop2->version == VOP_VERSION_RK3538 ||
		    vop2->version == VOP_VERSION_RK3576) {
			bool zme_dering_en = false;

			if ((yrgb_hor_scl_mode == SCALE_UP && hscl_filter_mode == VOP2_SCALE_UP_ZME) ||
			    (yrgb_ver_scl_mode == SCALE_UP && vscl_filter_mode == VOP2_SCALE_UP_ZME))
				zme_dering_en = true;

			VOP_SCL_SET(vop2, win, zme_dering_para, 0x04100d10);/* Recommended configuration from the algorithm */
			VOP_SCL_SET(vop2, win, zme_dering_en, zme_dering_en);
		}

		if (win->regs->scl->zme_xscl_coe_sel.mask) {
			zme_coe_sel = rk3538_zme_scl_coe_sel(src_w, dst_w);
			VOP_SCL_SET(vop2, win, zme_xscl_coe_sel, zme_coe_sel);
		}

		if (win->regs->scl->zme_yscl_coe_sel.mask) {
			zme_coe_sel = rk3538_zme_scl_coe_sel(src_h, dst_h);
			VOP_SCL_SET(vop2, win, zme_yscl_coe_sel, zme_coe_sel);
		}

		VOP_SCL_SET(vop2, win, xgt_en, xgt_en);
		VOP_SCL_SET(vop2, win, xavg_en, xavg_en);
		VOP_SCL_SET(vop2, win, xgt_mode, xgt2 ? 0 : 1);
	}

	/* vop2 and linear mode only can support gt */
	if (!is_vop3(vop2) ||
	    (!vpstate->afbc_en && !vpstate->tiled_en) ||
	    win_data->vsd_pre_filter_mode == VOP3_PRE_SCALE_DOWN_GT) {
		VOP_SCL_SET(vop2, win, vsd_yrgb_gt4, ygt4);
		VOP_SCL_SET(vop2, win, vsd_yrgb_gt2, ygt2);
		VOP_SCL_SET(vop2, win, vsd_avg4, 0);
		VOP_SCL_SET(vop2, win, vsd_avg2, 0);
	} else {
		VOP_SCL_SET(vop2, win, vsd_yrgb_gt4, 0);
		VOP_SCL_SET(vop2, win, vsd_yrgb_gt2, 0);
		VOP_SCL_SET(vop2, win, vsd_avg4, ygt4);
		VOP_SCL_SET(vop2, win, vsd_avg2, ygt2);
	}

	VOP_SCL_SET(vop2, win, yrgb_hor_scl_mode, yrgb_hor_scl_mode);
	VOP_SCL_SET(vop2, win, yrgb_ver_scl_mode, yrgb_ver_scl_mode);

	VOP_SCL_SET(vop2, win, yrgb_hscl_filter_mode, hscl_filter_mode);
	VOP_SCL_SET(vop2, win, yrgb_vscl_filter_mode, vscl_filter_mode);
	if (vop2->version >= VOP_VERSION_RK3572)
		VOP_SCL_SET(vop2, win, yrgb_anei_en, 1);
	VOP_SCL_SET(vop2, win, bic_coe_sel, 0);

	if (info->is_yuv) {
		ygt4 = ygt2 = 0;

		if (!is_vop3(vop2) ||
		    (!vpstate->afbc_en && !vpstate->tiled_en) ||
		    win_data->vsd_pre_filter_mode == VOP3_PRE_SCALE_DOWN_GT) {
			if (vop2->version == VOP_VERSION_RK3528 && src_w > 1920) {
				/* rk3528 does not support avg, so no need to consider ygt at avg filter mode here */
				if (cbcr_src_h >= (100 * dst_h / 35))
					ygt4 = 1;
				else if ((cbcr_src_h >= 100 * dst_h / 65) && (cbcr_src_h < 100 * dst_h / 35))
					ygt2 = 1;
			} else if (vsd_filter_mode == VOP2_SCALE_DOWN_ZME &&
				   dst_h < mode->hdisplay >> 1) {
				if (cbcr_src_h >= (6 * dst_h))
					ygt4 = 1;
				else if (cbcr_src_h >= (3 * dst_h))
					ygt2 = 1;
			} else if (vsd_filter_mode == VOP2_SCALE_DOWN_ZME) {
				if (cbcr_src_h >= (8 * dst_h))
					ygt4 = 1;
				else if (cbcr_src_h >= (4 * dst_h))
					ygt2 = 1;
			} else if (vsd_filter_mode != VOP2_SCALE_DOWN_AVG) {
				/* avg vsd filter mode can't support ygt */
				if (cbcr_src_h >= (4 * dst_h))
					ygt4 = 1;
				else if (cbcr_src_h >= (2 * dst_h))
					ygt2 = 1;
			}

			if (ygt4)
				cbcr_src_h >>= 2;
			else if (ygt2)
				cbcr_src_h >>= 1;
		}
		VOP_SCL_SET(vop2, win, vsd_cbcr_gt4, ygt4);
		VOP_SCL_SET(vop2, win, vsd_cbcr_gt2, ygt2);

		if (!is_vop3(vop2)) {
			cbcr_hor_scl_mode = scl_get_scl_mode(cbcr_src_w, dst_w);
			cbcr_ver_scl_mode = scl_get_scl_mode(cbcr_src_h, dst_h);

			val = vop2_scale_factor(cbcr_hor_scl_mode, hscl_filter_mode,
						cbcr_src_w, dst_w);
			VOP_SCL_SET(vop2, win, scale_cbcr_x, val);
			val = vop2_scale_factor(cbcr_ver_scl_mode, vscl_filter_mode,
						cbcr_src_h, dst_h);
			VOP_SCL_SET(vop2, win, scale_cbcr_y, val);

			VOP_SCL_SET(vop2, win, cbcr_hor_scl_mode, cbcr_hor_scl_mode);
			VOP_SCL_SET(vop2, win, cbcr_ver_scl_mode, cbcr_ver_scl_mode);
			VOP_SCL_SET(vop2, win, cbcr_hscl_filter_mode, hscl_filter_mode);
			VOP_SCL_SET(vop2, win, cbcr_vscl_filter_mode, vscl_filter_mode);
		}
	}
}

static bool vop2_is_full_range_csc_mode(int csc_mode)
{
	switch (csc_mode) {
	case CSC_BT601L:
	case CSC_BT709L:
	case CSC_BT709L_13BIT:
	case CSC_BT2020L_13BIT:
	case CSC_BT2020L:
		return false;
	case CSC_BT601F:
	case CSC_BT709F_13BIT:
	case CSC_BT2020F_13BIT:
		return true;
	default:
		DRM_ERROR("Unsupported csc mode:%d\n", csc_mode);
		return true;
	}
}

static enum vop_csc_format vop2_convert_csc_mode(enum drm_color_encoding color_encoding,
						 enum drm_color_range color_range,
						 int bit_depth)
{
	bool full_range = color_range == DRM_COLOR_YCBCR_FULL_RANGE ? 1 : 0;
	enum vop_csc_format csc_mode = CSC_BT709L;

	switch (color_encoding) {
	case DRM_COLOR_YCBCR_BT601:
		if (full_range)
			csc_mode = CSC_BT601F;
		else
			csc_mode = CSC_BT601L;
		break;

	case DRM_COLOR_YCBCR_BT709:
		if (full_range) {
			csc_mode = bit_depth == CSC_13BIT_DEPTH ? CSC_BT709F_13BIT : CSC_BT601F;
			if (bit_depth != CSC_13BIT_DEPTH)
				DRM_DEBUG("Unsupported bt709f at 10bit csc depth, use bt601f instead\n");
		} else {
			csc_mode = CSC_BT709L;
		}
		break;

	case DRM_COLOR_YCBCR_BT2020:
		if (full_range) {
			csc_mode = bit_depth == CSC_13BIT_DEPTH ? CSC_BT2020F_13BIT : CSC_BT601F;
			if (bit_depth != CSC_13BIT_DEPTH)
				DRM_DEBUG("Unsupported bt2020f at 10bit csc depth, use bt601f instead\n");
		} else {
			csc_mode = bit_depth == CSC_13BIT_DEPTH ? CSC_BT2020L_13BIT : CSC_BT2020L;
		}
		break;

	default:
		DRM_ERROR("Unsupported color_encoding:%d\n", color_encoding);
	}

	return csc_mode;
}

static bool vop2_is_allwin_disabled(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	unsigned long win_mask = vp->win_mask;
	struct vop2_win *win;
	int phys_id;

	for_each_set_bit(phys_id, &win_mask, ROCKCHIP_MAX_LAYER) {
		win = vop2_find_win_by_phys_id(vop2, phys_id);
		if (VOP_WIN_GET(vop2, win, enable) != 0)
			return false;
	}

	return true;
}

static void vop2_disable_all_planes_for_crtc(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct vop2_win *win;
	unsigned long win_mask = vp->win_mask;
	int phys_id, ret;
	bool active, need_wait_win_disabled = false;

	for_each_set_bit(phys_id, &win_mask, ROCKCHIP_MAX_LAYER) {
		win = vop2_find_win_by_phys_id(vop2, phys_id);
		need_wait_win_disabled |= VOP_WIN_GET(vop2, win, enable);
		vop2_win_disable(win, false);
	}

	if (need_wait_win_disabled) {
		vop2_cfg_done(crtc);
		ret = readx_poll_timeout_atomic(vop2_is_allwin_disabled, crtc,
						active, active, VOP2_READ_POLL_DELAY_US,
						500 * 1000);
		if (ret)
			DRM_DEV_ERROR(vop2->dev, "wait win close timeout\n");
	}
}

static bool vop3_csc_is_r2r_y2y_mode(struct post_csc_convert_mode convert_mode,
				     struct post_csc *csc_cfg)
{
	if (convert_mode.is_input_yuv != convert_mode.is_output_yuv)
		return false;

	if (csc_cfg && csc_cfg->csc_enable)
		return true;

	if (convert_mode.is_input_full_range != convert_mode.is_output_full_range)
		return true;

	if (convert_mode.input_color_encoding != convert_mode.output_color_encoding)
		return true;

	return false;
}

static void vop2_plane_setup_r2y_csc_mode(struct vop2_video_port *vp,
					  struct vop2_plane_state *vpstate)
{
	struct drm_plane_state *pstate = &vpstate->base;
	struct drm_crtc *crtc = pstate->crtc;
	struct vop2 *vop2 = vp->vop2;
	struct drm_plane *plane;
	struct vop2_win *win;
	struct drm_rect *dest;
	struct drm_plane_state *pstate_poll;
	struct vop2_plane_state *vpstate_poll;
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(vp->rockchip_crtc.crtc.state);
	u32 max_yuv_plane = 0, plane_area;
	enum drm_color_encoding r2y_csc_color_encoding;
	enum drm_color_range r2y_csc_color_range;
	enum drm_color_encoding max_yuv_plane_color_encoding = DRM_COLOR_YCBCR_BT601;

	drm_atomic_crtc_for_each_plane(plane, crtc) {
		win = to_vop2_win(plane);

		pstate_poll = win->base.state;

		if (!pstate_poll || !pstate_poll->fb)
			continue;

		vpstate_poll = to_vop2_plane_state(pstate_poll);
		dest = &vpstate_poll->dest;

		if (pstate_poll->fb->format->is_yuv) {
			plane_area = drm_rect_width(dest) * drm_rect_height(dest);
			/* find yuv plane with largest area */
			if (max_yuv_plane < plane_area) {
				max_yuv_plane = plane_area;
				max_yuv_plane_color_encoding =
					pstate_poll->color_encoding;
			}
		}
	}

	vpstate->r2y_en = 1;
	r2y_csc_color_encoding = vcstate->color_encoding;
	r2y_csc_color_range = vcstate->color_range;

	if ((vop2->version == VOP_VERSION_RK3528 ||
	     vop2->version == VOP_VERSION_RK3576) && max_yuv_plane) {
		r2y_csc_color_encoding = max_yuv_plane_color_encoding;
		r2y_csc_color_range = DRM_COLOR_YCBCR_LIMITED_RANGE;
	}

	vpstate->csc_mode = vop2_convert_csc_mode(r2y_csc_color_encoding,
						  r2y_csc_color_range,
						  CSC_10BIT_DEPTH);

	/*
	 * VOP YUV overlay only can support YUV limit range input for Soc before RK3572,
	 * so force select BT601L to do R2Y.
	 */
	if (vcstate->yuv_overlay && vpstate->csc_mode == CSC_BT601F &&
	    vop2->version < VOP_VERSION_RK3572)
		vpstate->csc_mode = CSC_BT601L;
}

/*
 * colorspace path:
 *      Input        Win csc                     Output
 * 1. YUV(2020)  --> Y2R->2020To709->R2Y   --> YUV_OUTPUT(601/709)
 *    RGB        --> R2Y                  __/
 *
 * 2. YUV(2020)  --> bypasss               --> YUV_OUTPUT(2020)
 *    RGB        --> 709To2020->R2Y       __/
 *
 * 3. YUV(2020)  --> Y2R->2020To709        --> RGB_OUTPUT(709)
 *    RGB        --> R2Y                  __/
 *
 * 4. YUV(601/709)-> Y2R->709To2020->R2Y   --> YUV_OUTPUT(2020)
 *    RGB        --> 709To2020->R2Y       __/
 *
 * 5. YUV(601/709)-> bypass                --> YUV_OUTPUT(709)
 *    RGB        --> R2Y                  __/
 *
 * 6. YUV(601/709)-> bypass                --> YUV_OUTPUT(601)
 *    RGB        --> R2Y(601)             __/
 *
 * 7. YUV        --> Y2R(709)              --> RGB_OUTPUT(709)
 *    RGB        --> bypass               __/
 *
 * 8. RGB        --> 709To2020->R2Y        --> YUV_OUTPUT(2020)
 *
 * 9. RGB        --> R2Y(709)              --> YUV_OUTPUT(709)
 *
 * 10. RGB       --> R2Y(601)              --> YUV_OUTPUT(601)
 *
 * 11. RGB       --> bypass                --> RGB_OUTPUT(709)
 */

static void vop2_plane_setup_csc_mode(struct vop2_video_port *vp,
				      struct vop2_plane_state *vpstate)
{
	struct drm_plane_state *pstate = &vpstate->base;
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(vp->rockchip_crtc.crtc.state);
	struct vop2 *vop2 = vp->vop2;
	struct vop2_win *win = to_vop2_win(pstate->plane);
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_win_data *win_data = &vop2_data->win[win->win_id];
	int csc_y2r_bit_depth = CSC_10BIT_DEPTH;
	int input_color_range = pstate->color_range;
	bool is_input_yuv = pstate->fb->format->is_yuv;
	bool is_output_yuv = vcstate->yuv_overlay;

	if (win->feature & WIN_FEATURE_Y2R_13BIT_DEPTH)
		csc_y2r_bit_depth = CSC_13BIT_DEPTH;

	if ((win->feature & WIN_FEATURE_DCI) && vpstate->dci_data) {
		is_input_yuv = true;
		input_color_range = DRM_COLOR_YCBCR_FULL_RANGE;
	}

	vpstate->y2r_en = 0;
	vpstate->r2y_en = 0;
	vpstate->csc_mode = 0;

	/**
	 * DOVI core1 input format must YUV422, VOP win will do:
	 * [YUV420/422 -> YUV444], [YUV444 -> YUV422] -> core1
	 * DOVI core2 input format must RGB
	 */
	if (vop2_is_dovi_mode(vp)) {
		if (vpstate->dovi_input_type && !is_input_yuv)
			drm_err(vp->vop2, "DOVI core1 input format must YUV format\n");
		if (!vpstate->dovi_input_type && is_input_yuv)
			drm_err(vp->vop2, "DOVI core2 input format must RGB format\n");
		return;
	}

	if (is_vop3(vp->vop2)) {
		if (vpstate->hdr_in) {
			if (is_input_yuv) {
				vpstate->y2r_en = 1;
				vpstate->csc_mode = vop2_convert_csc_mode(pstate->color_encoding,
									  input_color_range,
									  CSC_13BIT_DEPTH);
			}
			if (!win->csc_coe_offset)
				return;
		} else if (vp->sdr2hdr_en) {
			if (is_input_yuv) {
				vpstate->y2r_en = 1;
				vpstate->csc_mode = vop2_convert_csc_mode(pstate->color_encoding,
									  input_color_range,
									  csc_y2r_bit_depth);
			}
			if (!win->csc_coe_offset)
				return;
		}
	} else {
		/* hdr2sdr and sdr2hdr will do csc itself */
		if (vpstate->hdr2sdr_en) {
			/*
			 * This is hdr2sdr enabled plane
			 * If it's RGB layer do hdr2sdr, we need to do r2y before send to hdr2sdr,
			 * because hdr2sdr only support yuv input.
			 */
			if (!is_input_yuv) {
				vpstate->r2y_en = 1;
				vpstate->csc_mode = vop2_convert_csc_mode(vcstate->color_encoding,
									  vcstate->color_range,
									  CSC_10BIT_DEPTH);
			}
			return;
		} else if (!vpstate->hdr_in && vp->sdr2hdr_en) {
			/*
			 * This is sdr2hdr enabled plane
			 * If it's YUV layer do sdr2hdr, we need to do y2r before send to sdr2hdr,
			 * because sdr2hdr only support rgb input.
			 */
			if (is_input_yuv) {
				vpstate->y2r_en = 1;
				vpstate->csc_mode = vop2_convert_csc_mode(pstate->color_encoding,
									  pstate->color_range,
									  csc_y2r_bit_depth);
			}
			return;
		}
	}

	if (win->csc_coe_offset) {
		struct post_csc_convert_mode convert_mode = {};
		bool dci_color_swap = false;

		convert_mode.is_input_yuv = is_input_yuv;
		convert_mode.input_color_encoding = pstate->color_encoding;
		convert_mode.is_input_full_range = pstate->color_range;
		convert_mode.pixel_depth = 10;
		convert_mode.coef_precision = win_data->csc_coe_bits;
		convert_mode.plat = vop2->version;
		convert_mode.swap_channels = 0;

		convert_mode.is_output_yuv = is_output_yuv;
		/* apart from bt2020, vop process recommends using bt709. */
		if (convert_mode.input_color_encoding != DRM_COLOR_YCBCR_BT2020)
			convert_mode.output_color_encoding = DRM_COLOR_YCBCR_BT709;
		else
			convert_mode.output_color_encoding = DRM_COLOR_YCBCR_BT2020;

		/* prefer full range for vop process */
		convert_mode.is_output_full_range = true;

		if (is_input_yuv && !is_output_yuv)
			vpstate->y2r_en = 1;
		else if (!is_input_yuv && is_output_yuv)
			vpstate->r2y_en = 1;

		/*
		 * When DCI is enabled, if DCI CSC performs an R2Y conversion
		 * and it is YUV overlay, the plane CSC needs to perform a
		 * YUV to VYU swap.
		 */
		if (vop2->version >= VOP_VERSION_RK3572 && vpstate->dci_en &&
		    !pstate->fb->format->is_yuv && vcstate->yuv_overlay)
			dci_color_swap = true;

		if (vop3_csc_is_r2r_y2y_mode(convert_mode, NULL) || dci_color_swap) {
			if (!convert_mode.is_input_yuv) {
				convert_mode.swap_channels = RK_PQ_CSC_V2_R2Y_R2R;
				vpstate->r2y_en = 1;
			} else {
				convert_mode.swap_channels = RK_PQ_CSC_V2_Y2R_Y2Y;
				vpstate->y2r_en = 1;
			}
		} else {
			convert_mode.swap_channels = 0;
		}

		rockchip_calc_post_csc(NULL, &vpstate->csc_coef, &convert_mode);
		vpstate->csc_mode = convert_mode.csc_mode;
	} else {
		if (is_input_yuv && !is_output_yuv) {
			vpstate->y2r_en = 1;
			vpstate->csc_mode = vop2_convert_csc_mode(pstate->color_encoding,
								  input_color_range,
								  csc_y2r_bit_depth);
		} else if (!is_input_yuv && is_output_yuv) {
			vop2_plane_setup_r2y_csc_mode(vp, vpstate);
		}
	}
}

static void vop2_axi_disable_irqs(struct vop2 *vop2)
{
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop_intr *intr;
	uint32_t irqs = BUS_ERROR_INTR | MMU_EN_INTR | WB_UV_FIFO_FULL_INTR |
				WB_YRGB_FIFO_FULL_INTR | WB_COMPLETE_INTR;
	uint32_t i;

	for (i = 0; i < vop2_data->nr_axi_intr; i++) {
		if (is_used_axi(vop2, i) == false)
			continue;
		intr = &vop2_data->axi_intr[i];
		VOP_INTR_SET_TYPE(vop2, intr, clear, irqs, 1);
		VOP_INTR_SET_TYPE(vop2, intr, enable, irqs, 0);
	}
}

static void vop2_axi_irqs_enable(struct vop2 *vop2)
{
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop_intr *intr;
	uint32_t irqs = BUS_ERROR_INTR | MMU_EN_INTR | WB_COMPLETE_INTR;
	uint32_t i;

	for (i = 0; i < vop2_data->nr_axi_intr; i++) {
		if (is_used_axi(vop2, i) == false)
			continue;
		intr = &vop2_data->axi_intr[i];
		VOP_INTR_SET_TYPE(vop2, intr, clear, irqs, 1);
		VOP_INTR_SET_TYPE(vop2, intr, enable, irqs, 1);
	}
}

static uint32_t vop2_read_and_clear_axi_irqs(struct vop2 *vop2, int index)
{
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop_intr *intr = &vop2_data->axi_intr[index];
	uint32_t irqs = BUS_ERROR_INTR | MMU_EN_INTR;
	uint32_t val;

	val = VOP_INTR_GET_TYPE(vop2, intr, status, irqs);
	if (val)
		VOP_INTR_SET_TYPE(vop2, intr, clear, val, 1);

	return val;
}

static void vop2_dsp_hold_valid_irq_enable(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	const struct vop_intr *intr = vp_data->intr;

	unsigned long flags;

	if (WARN_ON(!vop2->is_enabled))
		return;

	spin_lock_irqsave(&vop2->irq_lock, flags);

	VOP_INTR_SET_TYPE(vop2, intr, clear, DSP_HOLD_VALID_INTR, 1);
	VOP_INTR_SET_TYPE(vop2, intr, enable, DSP_HOLD_VALID_INTR, 1);

	spin_unlock_irqrestore(&vop2->irq_lock, flags);
}

static void vop2_dsp_hold_valid_irq_disable(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	const struct vop_intr *intr = vp_data->intr;
	unsigned long flags;

	if (WARN_ON(!vop2->is_enabled))
		return;

	spin_lock_irqsave(&vop2->irq_lock, flags);

	VOP_INTR_SET_TYPE(vop2, intr, enable, DSP_HOLD_VALID_INTR, 0);

	spin_unlock_irqrestore(&vop2->irq_lock, flags);
}

static void vop2_debug_irq_enable(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	const struct vop_intr *intr = vp_data->intr;
	uint32_t irqs = POST_BUF_EMPTY_INTR;

	VOP_INTR_SET_TYPE(vop2, intr, clear, irqs, 1);
	VOP_INTR_SET_TYPE(vop2, intr, enable, irqs, 1);
}

/*
 * (1) each frame starts at the start of the Vsync pulse which is signaled by
 *     the "FRAME_SYNC" interrupt.
 * (2) the active data region of each frame ends at dsp_vact_end
 * (3) we should program this same number (dsp_vact_end) into dsp_line_frag_num,
 *      to get "LINE_FLAG" interrupt at the end of the active on screen data.
 *
 * VOP_INTR_CTRL0.dsp_line_frag_num = VOP_DSP_VACT_ST_END.dsp_vact_end
 * Interrupts
 * LINE_FLAG -------------------------------+
 * FRAME_SYNC ----+                         |
 *                |                         |
 *                v                         v
 *                | Vsync | Vbp |  Vactive  | Vfp |
 *                        ^     ^           ^     ^
 *                        |     |           |     |
 *                        |     |           |     |
 * dsp_vs_end ------------+     |           |     |   VOP_DSP_VTOTAL_VS_END
 * dsp_vact_start --------------+           |     |   VOP_DSP_VACT_ST_END
 * dsp_vact_end ----------------------------+     |   VOP_DSP_VACT_ST_END
 * dsp_total -------------------------------------+   VOP_DSP_VTOTAL_VS_END
 */

static int vop2_core_clks_enable(struct vop2 *vop2)
{
	int ret;

	ret = clk_enable(vop2->hclk);
	if (ret < 0)
		return ret;

	ret = clk_enable(vop2->aclk);
	if (ret < 0)
		goto err_disable_hclk;

	ret = clk_enable(vop2->pclk);
	if (ret < 0)
		goto err_disable_aclk;

	return 0;

err_disable_aclk:
	clk_disable(vop2->aclk);
err_disable_hclk:
	clk_disable(vop2->hclk);
	return ret;
}

static void vop2_core_clks_disable(struct vop2 *vop2)
{
	clk_disable(vop2->pclk);
	clk_disable(vop2->aclk);
	clk_disable(vop2->hclk);
}

static void vop2_wb_connector_reset(struct drm_connector *connector)
{
	struct vop2_wb_connector_state *wb_state;

	if (connector->state) {
		__drm_atomic_helper_connector_destroy_state(connector->state);
		kfree(connector->state);
		connector->state = NULL;
	}

	wb_state = kzalloc(sizeof(*wb_state), GFP_KERNEL);
	if (wb_state)
		__drm_atomic_helper_connector_reset(connector, &wb_state->base);
}

static enum drm_connector_status
vop2_wb_connector_detect(struct drm_connector *connector, bool force)
{
	return connector_status_connected;
}

static void vop2_wb_connector_destroy(struct drm_connector *connector)
{
	drm_connector_cleanup(connector);
}

static struct drm_connector_state *
vop2_wb_connector_duplicate_state(struct drm_connector *connector)
{
	struct vop2_wb_connector_state *wb_state;

	if (WARN_ON(!connector->state))
		return NULL;

	wb_state = kzalloc(sizeof(*wb_state), GFP_KERNEL);
	if (!wb_state)
		return NULL;

	__drm_atomic_helper_connector_duplicate_state(connector, &wb_state->base);

	return &wb_state->base;
}

static int vop2_wb_connector_atomic_set_property(struct drm_connector *connector,
						 struct drm_connector_state *connector_state,
						 struct drm_property *property,
						 uint64_t val)
{
	struct drm_writeback_connector *wb_conn;
	struct vop2_wb *wb;

	wb_conn = container_of(connector, struct drm_writeback_connector, base);
	wb = container_of(wb_conn, struct vop2_wb, conn);

	if (property == wb->wb_source_prop) {
		wb->wb_source = val;
		return 0;
	}

	return 0;
}

static int vop2_wb_connector_atomic_get_property(struct drm_connector *connector,
						 const struct drm_connector_state *state,
						 struct drm_property *property,
						 uint64_t *val)
{
	struct drm_writeback_connector *wb_conn;
	struct vop2_wb *wb;

	wb_conn = container_of(connector, struct drm_writeback_connector, base);
	wb = container_of(wb_conn, struct vop2_wb, conn);

	if (property == wb->wb_source_prop) {
		*val = wb->wb_source;
		return 0;
	}

	return -EINVAL;
}

static const struct drm_connector_funcs vop2_wb_connector_funcs = {
	.reset = vop2_wb_connector_reset,
	.detect = vop2_wb_connector_detect,
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = vop2_wb_connector_destroy,
	.atomic_duplicate_state = vop2_wb_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
	.atomic_set_property = vop2_wb_connector_atomic_set_property,
	.atomic_get_property = vop2_wb_connector_atomic_get_property,
};

static int vop2_wb_connector_get_modes(struct drm_connector *connector)
{
	struct drm_display_mode *mode;
	int i;

	for (i = 0; i < 2; i++) {
		mode = drm_mode_create(connector->dev);
		if (!mode)
			break;

		mode->type = DRM_MODE_TYPE_PREFERRED | DRM_MODE_TYPE_DRIVER;
		mode->clock = 148500 >> i;
		mode->hdisplay = 1920 >> i;
		mode->hsync_start = 1930 >> i;
		mode->hsync_end = 1940 >> i;
		mode->htotal = 1990 >> i;
		mode->vdisplay = 1080 >> i;
		mode->vsync_start = 1090 >> i;
		mode->vsync_end = 1100 >> i;
		mode->vtotal = 1110 >> i;
		mode->flags = 0;

		drm_mode_set_name(mode);
		drm_mode_probed_add(connector, mode);
	}
	return i;
}

static enum drm_mode_status
vop2_wb_connector_mode_valid(struct drm_connector *connector,
			       struct drm_display_mode *mode)
{

	struct drm_writeback_connector *wb_conn;
	struct vop2_wb *wb;
	struct vop2 *vop2;
	int w, h;

	wb_conn = container_of(connector, struct drm_writeback_connector, base);
	wb = container_of(wb_conn, struct vop2_wb, conn);
	vop2 = container_of(wb, struct vop2, wb);
	w = mode->hdisplay;
	h = mode->vdisplay;


	if (w > vop2->data->wb->max_output.width)
		return MODE_BAD_HVALUE;

	if (h > vop2->data->wb->max_output.height)
		return MODE_BAD_VVALUE;

	return MODE_OK;
}

static inline bool
vop2_wb_connector_changed_only(struct drm_crtc_state *cstate, struct drm_connector *conn)
{
	struct drm_crtc_state *old_state;
	u32 changed_connectors;

	old_state = drm_atomic_get_old_crtc_state(cstate->state, cstate->crtc);
	changed_connectors = cstate->connector_mask ^ old_state->connector_mask;

	return BIT(drm_connector_index(conn)) == changed_connectors;
}

static int vop2_wb_encoder_atomic_check(struct drm_encoder *encoder,
			       struct drm_crtc_state *cstate,
			       struct drm_connector_state *conn_state)
{
	struct vop2_wb_connector_state *wb_state = to_wb_state(conn_state);
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(cstate);
	struct vop2_video_port *vp = to_vop2_video_port(cstate->crtc);
	struct vop2 *vop2 = vp->vop2;
	struct drm_framebuffer *fb;
	struct drm_gem_object *obj, *uv_obj;
	struct rockchip_gem_object *rk_obj, *rk_uv_obj;
	struct vop2_win *win;
	struct vop2_plane_state *vpstate;
	u16 source_width, source_height;
	int i;

	/*
	 * No need for a full modested when the only connector changed is the
	 * writeback connector.
	 */
	if (cstate->connectors_changed &&
	    vop2_wb_connector_changed_only(cstate, conn_state->connector)) {
		cstate->connectors_changed = false;
		DRM_DEBUG("VP%d force change connectors_changed to false when only wb changed\n", vp->id);
	}

	if (!conn_state->writeback_job || !conn_state->writeback_job->fb)
		return 0;

	fb = conn_state->writeback_job->fb;
	DRM_DEV_DEBUG(vp->vop2->dev, "%d x % d\n", fb->width, fb->height);

	if (!fb->format->is_yuv && is_yuv_output(vcstate->bus_format) &&
	    vop2->version != VOP_VERSION_RK3572) {
		DRM_ERROR("YUV2RGB is not supported by writeback\n");
		return -EINVAL;
	}

	if (vop2->version == VOP_VERSION_RK3572 &&
	    vop2->wb.wb_source != ROCKCHIP_VOP2_PHY_ID_INVALID) {
		win = vop2_find_win_by_phys_id(vop2, vop2->wb.wb_source);
		if (!vop2_win_can_attach_to_vp(vp, win)) {
			drm_err(vop2->drm_dev, "writeback win[%s] can not use with vp%d\n",
				win->name, vp->id);
			return -EINVAL;
		}

		for (i = 1; i < vop2->data->wb->num_plane_source; i++) {
			if (vop2->wb.wb_source == vop2->data->wb->plane_source[i].type) {
				i--;
				break;
			}
		}

		wb_state->win_sel = i;
		wb_state->wb_source_win = win;

		vpstate = to_vop2_plane_state(win->base.state);
		source_width = drm_rect_width(&vpstate->src) >> 16;
		source_height = drm_rect_height(&vpstate->src) >> 16;
	} else {
		wb_state->wb_source_win = NULL;
		source_width = cstate->mode.hdisplay;
		source_height = cstate->mode.vdisplay;
	}

	/*
	 * For vop version of rk3568/88, a non-16pixel-aligned width will be round
	 * down to 16 pixel aligned by VOP hardware.
	 */
	if (vop2->version <= VOP_VERSION_RK3588) {
		if (fb->width & 0xf)
			drm_warn(vop2->drm_dev, "writeback width will be aligned down to %d\n",
				 ALIGN_DOWN(fb->width, 16));
	}

	if ((fb->width > source_width) ||
	    ((fb->height < source_height) &&
	    (fb->height != (source_height >> 1)))) {
		DRM_DEBUG_KMS("Invalid framebuffer size %ux%u, Only support x scale down and 1/2 y scale down\n",
				fb->width, fb->height);
		return -EINVAL;
	}

	wb_state->scale_x_factor = vop2_scale_factor(SCALE_DOWN, VOP2_SCALE_DOWN_BIL,
						     source_width, fb->width);
	wb_state->scale_x_en = (fb->width < source_width) ? 1 : 0;
	wb_state->scale_y_en = (fb->height < source_height) ? 1 : 0;

	if (!vop2_wb_format_supported(vop2, fb->format->format)) {
		DRM_DEBUG_KMS("Unsupported pixel format %p4cc\n", &fb->format->format);
		return -EINVAL;
	}

	wb_state->format = vop2_convert_wb_format(fb->format->format);
	if (wb_state->format < 0) {
		DRM_DEBUG_KMS("Invalid pixel format %p4cc\n", &fb->format->format);
		return -EINVAL;
	}

	wb_state->vp_id = vp->id;
	obj = fb->obj[0];
	rk_obj = to_rockchip_obj(obj);
	wb_state->yrgb_addr = rk_obj->dma_addr + fb->offsets[0];

	if (rockchip_drm_format_info_has_uv_plane(fb->format)) {
		uv_obj = fb->obj[1];
		rk_uv_obj = to_rockchip_obj(uv_obj);

		wb_state->uv_addr = rk_uv_obj->dma_addr + fb->offsets[1];
	}

	return 0;
}

static void vop2_wb_encoder_atomic_disable(struct drm_encoder *encoder,
					   struct drm_atomic_state *state)
{
	struct drm_crtc *crtc = encoder->crtc;
	struct vop2_video_port *vp = to_vop2_video_port(crtc);

	if (!crtc->state->active_changed && !crtc->state->mode_changed) {
		crtc->state->connectors_changed = false;
		DRM_DEBUG("VP%d force change connectors_changed to false when disable wb\n", vp->id);
	}
}

static const struct drm_encoder_helper_funcs vop2_wb_encoder_helper_funcs = {
	.atomic_check = vop2_wb_encoder_atomic_check,
	.atomic_disable = vop2_wb_encoder_atomic_disable,
};

static const struct drm_connector_helper_funcs vop2_wb_connector_helper_funcs = {
	.get_modes = vop2_wb_connector_get_modes,
	.mode_valid = vop2_wb_connector_mode_valid,
};


static int vop2_wb_connector_init(struct vop2 *vop2, int nr_crtcs)
{
	const struct vop2_data *vop2_data = vop2->data;
	struct drm_property *wb_source_prop;
	int ret;

	if (!vop2_data->wb)
		return 0;

	vop2->wb.conn.encoder.possible_crtcs = (1 << nr_crtcs) - 1;
	spin_lock_init(&vop2->wb.job_lock);
	drm_connector_helper_add(&vop2->wb.conn.base, &vop2_wb_connector_helper_funcs);

	ret = drm_writeback_connector_init(vop2->drm_dev, &vop2->wb.conn,
					   &vop2_wb_connector_funcs,
					   &vop2_wb_encoder_helper_funcs,
					   vop2_data->wb->formats,
					   vop2_data->wb->nformats,
					   vop2->wb.conn.encoder.possible_crtcs);
	if (ret) {
		DRM_DEV_ERROR(vop2->dev, "writeback connector init failed\n");
		return ret;
	}
	vop2->wb.regs = vop2_data->wb->regs;

	/* output from VP by default */
	vop2->wb.wb_source = ROCKCHIP_VOP2_PHY_ID_INVALID;

	if (vop2_data->wb->num_plane_source) {
		wb_source_prop = drm_property_create_enum(vop2->drm_dev, 0, "WB_SOURCE",
							  vop2_data->wb->plane_source,
							  vop2_data->wb->num_plane_source);
		if (!wb_source_prop) {
			drm_err(vop2, "Failed to create WB_SOURCE prop\n");
			return -ENOMEM;
		}

		drm_object_attach_property(&vop2->wb.conn.base.base, wb_source_prop,
					   ROCKCHIP_VOP2_PHY_ID_INVALID);
		vop2->wb.wb_source_prop = wb_source_prop;
	}

	return ret;
}

static void vop2_wb_connector_destory(struct vop2 *vop2)
{
	if (!vop2->wb.regs)
		return;

	drm_encoder_cleanup(&vop2->wb.conn.encoder);
	drm_connector_cleanup(&vop2->wb.conn.base);
	vop2->wb.regs = NULL;
}

static void vop2_wb_irqs_enable(struct vop2 *vop2)
{
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop_intr *intr = &vop2_data->axi_intr[0];
	uint32_t irqs = WB_UV_FIFO_FULL_INTR | WB_YRGB_FIFO_FULL_INTR;

	if (is_vop3(vop2))
		irqs |= WB_COMPLETE_INTR;

	VOP_INTR_SET_TYPE(vop2, intr, enable, irqs, 1);
}

static uint32_t vop2_read_and_clear_wb_irqs(struct vop2 *vop2)
{
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop_intr *intr = &vop2_data->axi_intr[0];
	uint32_t irqs = WB_UV_FIFO_FULL_INTR | WB_YRGB_FIFO_FULL_INTR | WB_COMPLETE_INTR;
	uint32_t val;

	val = VOP_INTR_GET_TYPE(vop2, intr, status, irqs);
	if (val)
		VOP_INTR_SET_TYPE(vop2, intr, clear, val, 1);


	return val;
}

static void vop2_wb_load_csc_coe(struct vop2 *vop2, struct rockchip_crtc_state *vcstate,
				 struct vop2_plane_state *vpstate, bool y2r, bool r2y)
{
	struct post_csc_convert_mode convert_mode = {};
	struct post_csc_coef csc_coef = {};
	uint32_t csc_coe_offset;
	uint32_t csc_pixel_depth = vop2->data->wb->csc_pixel_depth ?
					vop2->data->wb->csc_pixel_depth : 8;

	csc_coe_offset = vop2->data->wb->csc_coe_offset;
	if (!csc_coe_offset || (!y2r && !r2y))
		return;

	convert_mode.plat = vop2->version;
	convert_mode.pixel_depth = csc_pixel_depth;
	convert_mode.coef_precision = 10;
	convert_mode.swap_channels = RK_PQ_CSC_SWAP_NONE;
	convert_mode.is_output_full_range = true;
	convert_mode.output_color_encoding = DRM_COLOR_YCBCR_BT709;

	if (vpstate) {
		/*
		 * writeback source is plane.
		 * plane -> plane csc -> writeback csc -> output
		 *
		 * For RK3572, plane csc output is always full range,
		 * and plane csc output color encoding is
		 * BT.709 or BT.2020.
		 */
		if (vpstate->base.color_encoding == DRM_COLOR_YCBCR_BT2020)
			convert_mode.input_color_encoding = DRM_COLOR_YCBCR_BT2020;
		else
			convert_mode.input_color_encoding = DRM_COLOR_YCBCR_BT709;
		convert_mode.is_input_full_range = true;
	} else {
		/* writeback source is vp */
		convert_mode.input_color_encoding = vcstate->color_encoding;
		convert_mode.is_input_full_range =
			vcstate->color_range == DRM_COLOR_YCBCR_FULL_RANGE;
	}

	if (y2r) {
		convert_mode.is_input_yuv = true;
		convert_mode.is_output_yuv = false;
	} else {
		convert_mode.is_input_yuv = false;
		convert_mode.is_output_yuv = true;
	}

	rockchip_calc_post_csc(NULL, &csc_coef, &convert_mode);
	vop2_load_csc_coe(vop2, csc_coe_offset, &csc_coef);
}

static void vop2_wb_commit(struct drm_crtc *crtc)
{
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct vop2_wb *wb = &vop2->wb;
	struct drm_writeback_connector *wb_conn = &wb->conn;
	struct drm_connector_state *conn_state = wb_conn->base.state;
	struct vop2_wb_connector_state *wb_state;
	struct vop2_plane_state *vpstate = NULL;
	unsigned long flags;
	uint32_t fifo_throd;
	uint8_t r2y, y2r;
	bool input_yuv;

	if (!vop2->wb.regs)
		return;

	if (!conn_state)
		return;
	wb_state = to_wb_state(conn_state);

	if (wb_state->vp_id != vp->id)
		return;

	if (conn_state->writeback_job && conn_state->writeback_job->fb) {
		struct drm_framebuffer *fb = conn_state->writeback_job->fb;

		rockchip_drm_dbg(vop2->dev, VOP_DEBUG_WB,
				 "Enable wb %ux%u fmt: %u pitches: %d addr: %pad",
				 fb->width, fb->height, wb_state->format,
				 fb->pitches[0], &wb_state->yrgb_addr);

		drm_writeback_queue_job(wb_conn, conn_state);
		if (!vp->enabled_win_mask) {
			drm_warn(vop2->drm_dev, "Writeback can not work when all plane are disabled!");
			drm_writeback_signal_completion(&vop2->wb.conn, 0);
			return;
		}

		if (vop2->version < VOP_VERSION_RK3576) {
			spin_lock_irqsave(&wb->job_lock, flags);
			wb->jobs[wb->job_index].pending = true;
			wb->job_index++;
			if (wb->job_index >= VOP2_WB_JOB_MAX)
				wb->job_index = 0;
			spin_unlock_irqrestore(&wb->job_lock, flags);
		}

		fifo_throd = fb->pitches[0] >> 4;
		if (fifo_throd >= vop2->data->wb->fifo_depth)
			fifo_throd = vop2->data->wb->fifo_depth;

		if (wb_state->wb_source_win) {
			vpstate = to_vop2_plane_state(wb_state->wb_source_win->base.state);
			if (vpstate->y2r_en)
				input_yuv = false;
			else if (vpstate->r2y_en)
				input_yuv = true;
			else if (vpstate->format < VOP2_FMT_YUV420SP)
				input_yuv = false;
			else
				input_yuv = true;

			VOP_MODULE_SET(vop2, wb, win_src_height,
				       (drm_rect_height(&vpstate->src) >> 16) - 1);
			VOP_MODULE_SET(vop2, wb, win_en, 1);
			VOP_MODULE_SET(vop2, wb, win_sel, wb_state->win_sel);
		} else {
			/* writeback from vp */
			input_yuv = vcstate->yuv_overlay;
			VOP_MODULE_SET(vop2, wb, win_en, 0);
			VOP_MODULE_SET(vop2, wb, win_sel, 0);
		}

		r2y = !input_yuv && fb->format->is_yuv;
		y2r = input_yuv && !fb->format->is_yuv;

		/*
		 * the vp_id register config done immediately
		 */
		VOP_MODULE_SET(vop2, wb, vp_id, wb_state->vp_id);
		VOP_MODULE_SET(vop2, wb, format, wb_state->format);
		VOP_MODULE_SET64(vop2, wb, yrgb_mst, wb_state->yrgb_addr);
		VOP_MODULE_SET64(vop2, wb, uv_mst, wb_state->uv_addr);
		VOP_MODULE_SET(vop2, wb, fifo_throd, fifo_throd);
		VOP_MODULE_SET(vop2, wb, scale_x_factor, wb_state->scale_x_factor);
		VOP_MODULE_SET(vop2, wb, scale_x_en, wb_state->scale_x_en);
		VOP_MODULE_SET(vop2, wb, scale_y_en, wb_state->scale_y_en);
		VOP_MODULE_SET(vop2, wb, r2y_en, r2y);
		VOP_MODULE_SET(vop2, wb, y2r_en, y2r);

		vop2_wb_load_csc_coe(vop2, vcstate, vpstate, y2r, r2y);

		/*
		 * From rk3576, VOP writeback can support oneshot mode, and
		 * at rk3576 writbeback oneshot mode must disable auto gating.
		 */
		if (!is_vop3(vop2) || vop2->version == VOP_VERSION_RK3528 ||
		    vop2->version == VOP_VERSION_RK3562) {
			VOP_MODULE_SET(vop2, wb, enable, 1);
		} else {
			bool one_frame_mode = true;

			VOP_MODULE_SET(vop2, wb, act_width, fb->width - 1);
			VOP_MODULE_SET(vop2, wb, vir_stride, fb->pitches[0] >> 2);
			VOP_MODULE_SET(vop2, wb, vir_stride_en, 1);
			VOP_MODULE_SET(vop2, wb, post_empty_stop_en, 1);
			if (one_frame_mode) {
				if (vop2->version == VOP_VERSION_RK3576)
					VOP_MODULE_SET(vop2, wb, auto_gating, 0);
				VOP_MODULE_SET(vop2, wb, one_frame_mode, 1);
				vop2_write_reg_uncached(vop2, &wb->regs->enable, 1);
			} else {
				VOP_MODULE_SET(vop2, wb, enable, 1);
			}
		}

		vop2_wb_irqs_enable(vop2);
		VOP_CTRL_SET(vop2, wb_dma_finish_and_en, 1);
	}
}

static void rk3568_crtc_load_lut(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_video_port_data *vp_data = &vop2->data->vp[vp->id];
	int dle = 0, i = 0;
	u8 vp_enable_gamma_nr = 0;

	for (i = 0; i < vop2->data->nr_vps; i++) {
		struct vop2_video_port *_vp = &vop2->vps[i];

		if (VOP_MODULE_GET(vop2, _vp, dsp_lut_en))
			vp_enable_gamma_nr++;
	}

	if (vop2->data->nr_gammas &&
	    vp_enable_gamma_nr >= vop2->data->nr_gammas &&
	    VOP_MODULE_GET(vop2, vp, dsp_lut_en) == 0) {
		DRM_INFO("only support %d gamma\n", vop2->data->nr_gammas);

		return;
	}

	spin_lock(&vop2->reg_lock);
	VOP_MODULE_SET(vop2, vp, dsp_lut_en, 0);
	vop2_cfg_done(crtc);
	spin_unlock(&vop2->reg_lock);

#define CTRL_GET(name) VOP_MODULE_GET(vop2, vp, name)
	readx_poll_timeout(CTRL_GET, dsp_lut_en, dle, !dle, 5, 33333);

	VOP_CTRL_SET(vop2, gamma_port_sel, vp->id);
	for (i = 0; i < vp_data->gamma_lut_len; i++)
		vop2_write_lut(vop2, i << 2, vp->lut[i]);

	spin_lock(&vop2->reg_lock);

	VOP_MODULE_SET(vop2, vp, dsp_lut_en, 1);
	vop2_write_reg_uncached(vop2, &vp->regs->gamma_update_en, 1);
	vp->gamma_lut_active = true;

	spin_unlock(&vop2->reg_lock);
#undef CTRL_GET
}

static void rk3588_crtc_load_lut(struct drm_crtc *crtc, u32 *lut)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_video_port_data *vp_data = &vop2->data->vp[vp->id];
	int i = 0;

	spin_lock(&vop2->reg_lock);

	if (vop2->version >= VOP_VERSION_RK3572)
		VOP_MODULE_SET(vop2, vp, gamma_ahb_en, 1);
	else
		VOP_CTRL_SET(vop2, gamma_port_sel, vp->id);
	for (i = 0; i < vp_data->gamma_lut_len; i++)
		vop2_write_lut(vop2, i << 2, lut[i]);
	if (vop2->version >= VOP_VERSION_RK3572)
		VOP_MODULE_SET(vop2, vp, gamma_ahb_en, 0);

	VOP_MODULE_SET(vop2, vp, dsp_lut_en, 1);
	vop2_write_reg_uncached(vop2, &vp->regs->gamma_update_en, 1);
	vp->gamma_lut_active = true;

	spin_unlock(&vop2->reg_lock);
}

static void vop2_crtc_load_lut(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;

	if (!vop2->is_enabled || !vp->lut || !vop2->lut_res.regs)
		return;

	if (vop2->version == VOP_VERSION_RK3568) {
		rk3568_crtc_load_lut(crtc);
	} else {
		struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
		const struct vop2_video_port_data *vp_data = &vop2->data->vp[vp->id];
		struct vop2_video_port *splice_vp = &vop2->vps[vp_data->splice_vp_id];

		rk3588_crtc_load_lut(&vp->rockchip_crtc.crtc, vp->lut);
		if (vcstate->splice_mode)
			rk3588_crtc_load_lut(&splice_vp->rockchip_crtc.crtc, vp->lut);
	}
}

static void rockchip_vop2_crtc_fb_gamma_set(struct drm_crtc *crtc, u16 red,
					    u16 green, u16 blue, int regno)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_video_port_data *vp_data = &vop2->data->vp[vp->id];
	u32 lut_len = vp_data->gamma_lut_len;
	u32 r, g, b;

	if (regno >= lut_len || !vp->lut)
		return;

	r = red * (lut_len - 1) / 0xffff;
	g = green * (lut_len - 1) / 0xffff;
	b = blue * (lut_len - 1) / 0xffff;
	vp->lut[regno] = b * lut_len * lut_len + g * lut_len + r;
}

static void rockchip_vop2_crtc_fb_gamma_get(struct drm_crtc *crtc, u16 *red,
				       u16 *green, u16 *blue, int regno)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_video_port_data *vp_data = &vop2->data->vp[vp->id];
	u32 lut_len = vp_data->gamma_lut_len;
	u32 r, g, b;

	if (regno >= lut_len || !vp->lut)
		return;

	b = (vp->lut[regno] / lut_len / lut_len) & (lut_len - 1);
	g = (vp->lut[regno] / lut_len) & (lut_len - 1);
	r = vp->lut[regno] & (lut_len - 1);
	*red = r * 0xffff / (lut_len - 1);
	*green = g * 0xffff / (lut_len - 1);
	*blue = b * 0xffff / (lut_len - 1);
}

static int vop2_crtc_legacy_gamma_set(struct drm_crtc *crtc, u16 *red,
				      u16 *green, u16 *blue, uint32_t size,
				      struct drm_modeset_acquire_ctx *ctx)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_video_port_data *vp_data = &vop2->data->vp[vp->id];
	int i;

	if (!vp->lut)
		return -EINVAL;

	if (size > vp_data->gamma_lut_len) {
		DRM_ERROR("gamma size[%d] out of video port%d gamma lut len[%d]\n",
			  size, vp->id, vp_data->gamma_lut_len);
		return -ENOMEM;
	}
	for (i = 0; i < size; i++)
		rockchip_vop2_crtc_fb_gamma_set(crtc, red[i], green[i],
						blue[i], i);
	vop2_crtc_load_lut(crtc);
	vop2_cfg_done(crtc);
	/*
	 * maybe appear the following case:
	 * -> set gamma
	 * -> config done
	 * -> atomic commit
	 *  --> update win format
	 *  --> update win address
	 *  ---> here maybe meet vop hardware frame start, and triggle some config take affect.
	 *  ---> as only some config take affect, this maybe lead to iommu pagefault.
	 *  --> update win size
	 *  --> update win other parameters
	 * -> config done
	 *
	 * so we add vop2_wait_for_fs_by_done_bit_status() to make sure the first config done take
	 * effect and then to do next frame config.
	 */
	if (VOP_MODULE_GET(vop2, vp, standby) == 0)
		vop2_wait_for_fs_by_done_bit_status(vp);

	return 0;
}

static int vop2_crtc_atomic_gamma_set(struct drm_crtc *crtc,
				      struct drm_crtc_state *old_state)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_video_port_data *vp_data = &vop2->data->vp[vp->id];
	struct drm_color_lut *lut = vp->gamma_lut;
	unsigned int i;

	for (i = 0; i < vp_data->gamma_lut_len; i++)
		rockchip_vop2_crtc_fb_gamma_set(crtc, lut[i].red, lut[i].green,
						lut[i].blue, i);
	vop2_crtc_load_lut(crtc);

	return 0;
}

static int vop2_crtc_atomic_cubic_lut_set(struct drm_crtc *crtc,
					  struct drm_crtc_state *old_state)
{
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct rockchip_drm_private *private = crtc->dev->dev_private;
	struct drm_color_lut *lut = vp->cubic_lut;
	struct vop2 *vop2 = vp->vop2;
	u32 *cubic_lut_kvaddr;
	dma_addr_t cubic_lut_mst;
	unsigned int i;

	if (!vp->cubic_lut_len) {
		DRM_ERROR("Video Port%d unsupported 3D lut\n", vp->id);
		return -ENODEV;
	}

	if (!private->cubic_lut[vp->id].enable) {
		if (!vp->cubic_lut_gem_obj) {
			size_t size = (vp->cubic_lut_len + 1) / 2 * 16;

			vp->cubic_lut_gem_obj = rockchip_gem_create_object(crtc->dev, size, true, 0);
			if (IS_ERR(vp->cubic_lut_gem_obj))
				return -ENOMEM;
		}

		cubic_lut_kvaddr = (u32 *)vp->cubic_lut_gem_obj->kvaddr;
		cubic_lut_mst = vp->cubic_lut_gem_obj->dma_addr;
	} else {
		cubic_lut_kvaddr = private->cubic_lut[vp->id].offset + private->cubic_lut_kvaddr;
		cubic_lut_mst = private->cubic_lut[vp->id].offset + private->cubic_lut_dma_addr;
	}

	for (i = 0; i < vp->cubic_lut_len / 2; i++) {
		*cubic_lut_kvaddr++ = (lut[2 * i].red & 0xfff) +
					((lut[2 * i].green & 0xfff) << 12) +
					((lut[2 * i].blue & 0xff) << 24);
		*cubic_lut_kvaddr++ = ((lut[2 * i].blue & 0xf00) >> 8) +
					((lut[2 * i + 1].red & 0xfff) << 4) +
					((lut[2 * i + 1].green & 0xfff) << 16) +
					((lut[2 * i + 1].blue & 0xf) << 28);
		*cubic_lut_kvaddr++ = (lut[2 * i + 1].blue & 0xff0) >> 4;
		*cubic_lut_kvaddr++ = 0;
	}

	if (vp->cubic_lut_len % 2) {
		*cubic_lut_kvaddr++ = (lut[2 * i].red & 0xfff) +
					((lut[2 * i].green & 0xfff) << 12) +
					((lut[2 * i].blue & 0xff) << 24);
		*cubic_lut_kvaddr++ = (lut[2 * i].blue & 0xf00) >> 8;
		*cubic_lut_kvaddr++ = 0;
		*cubic_lut_kvaddr = 0;
	}

	VOP_MODULE_SET(vop2, vp, lut_dma_rid, vp->lut_dma_rid - vp->id);
	VOP_MODULE_SET64(vop2, vp, cubic_lut_mst, cubic_lut_mst);
	VOP_MODULE_SET(vop2, vp, cubic_lut_update_en, 1);
	VOP_MODULE_SET(vop2, vp, cubic_lut_en, 1);
	VOP_CTRL_SET(vop2, lut_dma_en, 1);

	if (vcstate->splice_mode) {
		const struct vop2_video_port_data *vp_data = &vop2->data->vp[vp->id];
		struct vop2_video_port *splice_vp = &vop2->vps[vp_data->splice_vp_id];

		VOP_MODULE_SET64(vop2, splice_vp, cubic_lut_mst, cubic_lut_mst);
		VOP_MODULE_SET(vop2, splice_vp, cubic_lut_update_en, 1);
		VOP_MODULE_SET(vop2, splice_vp, cubic_lut_en, 1);
	}

	return 0;
}

static void vop2_attach_cubic_lut_prop(struct drm_crtc *crtc, unsigned int cubic_lut_size)
{
	struct rockchip_drm_private *private = crtc->dev->dev_private;

	drm_object_attach_property(&crtc->base, private->cubic_lut_prop, 0);
	drm_object_attach_property(&crtc->base, private->cubic_lut_size_prop, cubic_lut_size);
}

static bool vop2_skip_shared_vp(struct vop2 *vop2, int id)
{
	return vop2->shared_mode_res.shared_mode && !(vop2->shared_mode_res.vp_mask & BIT(id));
}

static bool vop2_skip_shared_plane(struct vop2 *vop2, int id)
{
	return vop2->shared_mode_res.shared_mode && !(vop2->shared_mode_res.plane_mask & BIT(id));
}

static void vop2_cubic_lut_init(struct vop2 *vop2)
{
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data;
	struct vop2_video_port *vp;
	struct drm_crtc *crtc;
	int i;

	for (i = 0; i < vop2_data->nr_vps; i++) {
		if (vop2_skip_shared_vp(vop2, i))
			continue;
		vp = &vop2->vps[i];
		crtc = &vp->rockchip_crtc.crtc;
		if (!crtc->dev)
			continue;
		vp_data = &vop2_data->vp[vp->id];
		vp->cubic_lut_len = vp_data->cubic_lut_len;

		if (vp->cubic_lut_len)
			vop2_attach_cubic_lut_prop(crtc, vp->cubic_lut_len);
	}
}

static int vop2_core_clks_prepare_enable(struct vop2 *vop2)
{
	int ret;

	ret = clk_prepare_enable(vop2->hclk);
	if (ret < 0) {
		dev_err(vop2->dev, "failed to enable hclk - %d\n", ret);
		return ret;
	}

	ret = clk_prepare_enable(vop2->aclk);
	if (ret < 0) {
		dev_err(vop2->dev, "failed to enable aclk - %d\n", ret);
		goto err;
	}

	ret = clk_prepare_enable(vop2->pclk);
	if (ret < 0) {
		drm_err(vop2, "failed to enable pclk - %d\n", ret);
		goto err1;
	}

	return 0;
err1:
	clk_disable_unprepare(vop2->aclk);
err:
	clk_disable_unprepare(vop2->hclk);

	return ret;
}

/*
 * VOP2 architecture
 *
 +----------+   +-------------+
 |  Cluster |   | Sel 1 from 6
 |  window0 |   |    Layer0   |              +---------------+    +-------------+    +-----------+
 +----------+   +-------------+              |N from 6 layers|    |             |    | 1 from 3  |
 +----------+   +-------------+              |   Overlay0    |    | Video Port0 |    |    RGB    |
 |  Cluster |   | Sel 1 from 6|              |               |    |             |    +-----------+
 |  window1 |   |    Layer1   |              +---------------+    +-------------+
 +----------+   +-------------+                                                      +-----------+
 +----------+   +-------------+                               +-->                   | 1 from 3  |
 |  Esmart  |   | Sel 1 from 6|              +---------------+    +-------------+    |   LVDS    |
 |  window0 |   |   Layer2    |              |N from 6 Layers     |             |    +-----------+
 +----------+   +-------------+              |   Overlay1    +    | Video Port1 | +--->
 +----------+   +-------------+   -------->  |               |    |             |    +-----------+
 |  Esmart  |   | Sel 1 from 6|   -------->  +---------------+    +-------------+    | 1 from 3  |
 |  Window1 |   |   Layer3    |                               +-->                   |   MIPI    |
 +----------+   +-------------+                                                      +-----------+
 +----------+   +-------------+              +---------------+    +-------------+
 |  Smart   |   | Sel 1 from 6|              |N from 6 Layers|    |             |    +-----------+
 |  Window0 |   |    Layer4   |              |   Overlay2    |    | Video Port2 |    | 1 from 3  |
 +----------+   +-------------+              |               |    |             |    |   HDMI    |
 +----------+   +-------------+              +---------------+    +-------------+    +-----------+
 |  Smart   |   | Sel 1 from 6|                                                      +-----------+
 |  Window1 |   |    Layer5   |                                                      |  1 from 3 |
 +----------+   +-------------+                                                      |    eDP    |
 *                                                                                   +-----------+
 */
static void vop3_layer_map_initial(struct vop2 *vop2, uint32_t current_vp_id)
{
	uint16_t vp_id;
	struct drm_plane *plane = NULL;
	int i = 0;

	for (i = 0; i < vop2->data->nr_vps; i++)
		vop2->vps[i].win_mask = 0;

	drm_for_each_plane(plane, vop2->drm_dev) {
		struct vop2_win *win = to_vop2_win(plane);

		vp_id = VOP_CTRL_GET(vop2, win_vp_id[win->phys_id]);
		win->vp_mask = BIT(vp_id);
		win->old_vp_mask = win->vp_mask;
		vop2->vps[vp_id].win_mask |= BIT(win->phys_id);
	}
}

static void vop2_layer_map_initial(struct vop2 *vop2, uint32_t current_vp_id)
{
	struct vop2_layer *layer;
	struct vop2_video_port *vp;
	struct vop2_win *win;
	unsigned long win_mask;
	uint32_t used_layers = 0;
	uint16_t port_mux_cfg = 0;
	uint16_t port_mux;
	uint16_t vp_id;
	uint8_t nr_layers;
	int phys_id;
	int i, j;

	if (is_vop3(vop2)) {
		vop3_layer_map_initial(vop2, current_vp_id);
		return;
	}

	for (i = 0; i < vop2->data->nr_vps; i++) {
		vp_id = i;
		j = 0;
		vp = &vop2->vps[vp_id];
		vp->win_mask = vp->plane_mask;
		nr_layers = hweight32(vp->win_mask);
		win_mask = vp->win_mask;
		for_each_set_bit(phys_id, &win_mask, ROCKCHIP_MAX_LAYER) {
			layer = &vop2->layers[used_layers + j];
			win = vop2_find_win_by_phys_id(vop2, phys_id);
			VOP_CTRL_SET(vop2, win_vp_id[phys_id], vp_id);
			VOP_MODULE_SET(vop2, layer, layer_sel, win->layer_sel_id[vp_id]);
			win->vp_mask = BIT(i);
			win->old_vp_mask = win->vp_mask;
			layer->win_phys_id = win->phys_id;
			win->layer_id = layer->id;
			j++;
			DRM_DEV_DEBUG(vop2->dev, "layer%d select %s for vp%d phys_id: %d\n",
				      layer->id, win->name, vp_id, phys_id);
		}
		used_layers += nr_layers;
	}

	/*
	 * The last Video Port(VP2 for RK3568, VP3 for RK3588) is fixed
	 * at the last level of the all the mixers by hardware design,
	 * so we just need to handle (nr_vps - 1) vps here.
	 */
	used_layers = 0;
	for (i = 0; i < vop2->data->nr_vps - 1; i++) {
		vp = &vop2->vps[i];
		used_layers += hweight32(vp->win_mask);
		if (used_layers == 0)
			port_mux = 8;
		else
			port_mux = used_layers - 1;
		port_mux_cfg |= port_mux << (vp->id * 4);
	}

	/* the last VP is fixed */
	if (vop2->data->nr_vps >= 1)
		port_mux_cfg |= 7 << (4 * (vop2->data->nr_vps - 1));
	vop2->port_mux_cfg = port_mux_cfg;
	VOP_CTRL_SET(vop2, ovl_port_mux_cfg, port_mux_cfg);

}

static void rk3588_vop2_regsbak(struct vop2 *vop2)
{
	uint32_t *base = vop2->base_res.regs;
	int i;

	/*
	 * No need to backup DSC/GAMMA_LUT/BPP_LUT/MMU
	 */
	for (i = 0; i < (0x2000 >> 2); i++)
		vop2->regsbak[i] = base[i];
}

static int vop3_get_esmart_lb_mode(struct vop2 *vop2)
{
	int i;
	const struct vop2_esmart_lb_map *esmart_lb_mode_map = vop2->data->esmart_lb_mode_map;

	if (!esmart_lb_mode_map)
		return vop2->esmart_lb_mode;

	for (i = 0; i < vop2->data->esmart_lb_mode_num; i++) {
		if (vop2->esmart_lb_mode == esmart_lb_mode_map->lb_mode)
			return esmart_lb_mode_map->lb_map_value;
		esmart_lb_mode_map++;
	}

	if (i == vop2->data->esmart_lb_mode_num)
		DRM_WARN("Unsupported esmart_lb_mode:%d\n", vop2->esmart_lb_mode);

	return vop2->data->esmart_lb_mode_map[0].lb_map_value;
}

static bool vop2_non_overlay_mode(struct vop2 *vop2)
{
	struct vop2_video_port *vp;
	int i;
	bool non_ovl_mode = true;

	for (i = 0; i < vop2->data->nr_vps; i++) {
		vp = &vop2->vps[i];
		if (vp->nr_layers > 1 || vp->has_scale_down_layer) {
			non_ovl_mode = false;
			break;
		}
	}

	return non_ovl_mode;
}

/*
 * POST_BUF_EMPTY will cause hundreds thousands of interrupts strom per
 * second.
 */

#define POST_BUF_EMPTY_COUNT_PER_MINUTE    100
static DEFINE_RATELIMIT_STATE(post_buf_empty_handler_rate, 5 * HZ, 10);

static int vop2_post_buf_empty_handler_rate_limit(void)
{
	return __ratelimit(&post_buf_empty_handler_rate);
}

static void vop2_reset_post_buf_empty_handler_rate_limit(struct vop2 *vop2)
{
	vop2->post_buf_empty.begin = 0;
	vop2->post_buf_empty.count = 0;
}

static void vop2_handle_post_buf_empty(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct rockchip_drm_private *private = vop2->drm_dev->dev_private;
	struct vop2_err_event *event = &vop2->post_buf_empty;
	enum rockchip_drm_error_event_type type;

	if (!vop2->report_post_buf_empty)
		return;

	/*
	 * No need to handle POST_BUF_EMPTY if we are in iommu fault,
	 * because we will try to recovery from the iommu fault handle
	 */
	if (vop2->iommu_fault_in_progress)
		return;

	if (!event->begin)
		event->begin = jiffies;

	if (vop2_post_buf_empty_handler_rate_limit())
		event->count++;

	if (time_is_before_jiffies(event->begin + 60 * HZ)) {
		if (event->count >= POST_BUF_EMPTY_COUNT_PER_MINUTE) {
			/*
			 * Request userspace disable then enable all display
			 * pipeline if still POST_BUF_EMPTY in non-overlay
			 * and non-scale mode
			 */
			if (vop2_non_overlay_mode(vop2))
				type = ROCKCHIP_DRM_ERROR_EVENT_REQUEST_RESET;
			else
				type = ROCKCHIP_DRM_ERROR_EVENT_POST_BUF_EMPTY;
			rockchip_drm_send_error_event(private, type);
		}

		DRM_DEV_ERROR(vop2->dev, "post_buf_err event count: %lld\n", event->count);

		event->begin = 0;
		event->count = 0;
	}
}

static void vop2_initial(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	uint32_t current_vp_id = vp->id;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	struct vop2_wb *wb = &vop2->wb;
	int ret;

	if (vop2->enable_count == 0) {
		ret = pm_runtime_get_sync(vop2->dev);
		if (ret < 0) {
			DRM_DEV_ERROR(vop2->dev, "failed to get pm runtime: %d\n", ret);
			return;
		}

		ret = vop2_core_clks_prepare_enable(vop2);
		if (ret) {
			pm_runtime_put_sync(vop2->dev);
			return;
		}

		vop2->aclk_current_freq = clk_get_rate(vop2->aclk);

		if (vop2_soc_is_rk3566())
			VOP_CTRL_SET(vop2, otp_en, 1);

		/*
		 * Close dynamic turn on/off rk3588 PD_ESMART and keep esmart pd on when enable
		 *
		 * This should be before read regs to regsbak, otherwise all the power down module
		 * register is zero.
		 */
		if (vop2->version == VOP_VERSION_RK3588) {
			struct vop2_power_domain *esmart_pd = vop2_find_pd_by_id(vop2, VOP2_PD_ESMART);
			u32 pd_offset = esmart_pd->data->regs->pd.offset;

			/*
			 * Get power_ctrl default value and backup to regsbak,
			 * so we can config pd register correctly as expected.
			 */
			vop2->regsbak[pd_offset >> 2] = vop2_readl(vop2, pd_offset);
			if (vop2_power_domain_status(esmart_pd))
				esmart_pd->on = true;
			else
				vop2_power_domain_on(esmart_pd);

			if (vop2->data->nr_dscs) {
				struct vop2_dsc *dsc;
				int i = 0;

				for (i = 0; i < vop2->data->nr_dscs; i++) {
					dsc = &vop2->dscs[i];

					if (!dsc->pd)
						continue;

					/* To access dsc register must after enable dsc pd and release reset */
					if (!vop2_power_domain_status(dsc->pd) ||
					    !VOP_MODULE_GET(vop2, dsc, rst_deassert))
						continue;

					dsc->enabled = VOP_MODULE_GET(vop2, dsc, dsc_en);

					if (dsc->enabled) {
						dsc->attach_vp_id = VOP_MODULE_GET(vop2, dsc,
										   dsc_port_sel);
						dsc->pd->vp_mask = BIT(dsc->attach_vp_id);
						dsc->pd->on = true;
						dsc->pd->ref_count++;
					}
				}
			}
		} else {
			struct vop2_power_domain *pd, *n;

			list_for_each_entry_safe_reverse(pd, n, &vop2->pd_list_head, list) {
				if (vop2_power_domain_status(pd)) {
					pd->on = true;
				} else {
					u32 pd_offset = pd->data->regs->pd.offset;

					vop2->regsbak[pd_offset >> 2] = vop2_readl(vop2, pd_offset);
					vop2_power_domain_on(pd);
				}
			}
		}

		/*
		 * rk3588 don't support access mmio by memcpy
		 */
		if (vop2->version == VOP_VERSION_RK3588)
			rk3588_vop2_regsbak(vop2);
		else
			memcpy(vop2->regsbak, vop2->base_res.regs, vop2->len);
		if (vop2->wb.regs) {
			VOP_MODULE_SET(vop2, wb, axi_yrgb_id, 0xd);
			VOP_MODULE_SET(vop2, wb, axi_uv_id, 0xe);
		}
		vop2_wb_cfg_done(vp);

		if (is_vop3(vop2)) {
			VOP_CTRL_SET(vop2, dsp_vs_t_sel, 0);
			VOP_CTRL_SET(vop2, esmart_lb_mode, vop3_get_esmart_lb_mode(vop2));
		}

		VOP_CTRL_SET(vop2, auto_cs_en, 1);
		VOP_CTRL_SET(vop2, auto_cs_mode, 1);

		/*
		 * On RK3538/RK3572, the bit width of fbc_timeout_cnt is insufficient,
		 * resulting in poor latency tolerance, Otherwise, POST_BUF_EMPTY error
		 * may occur at poor system bandwidth conditions.
		 */
		if (vop2->version == VOP_VERSION_RK3538 || vop2->version == VOP_VERSION_RK3572)
			VOP_CTRL_SET(vop2, fbc_timeout_en, 0);

		/*
		 * This is unused and error init value for rk3528/rk3562 vp1, if less of this config,
		 * vp1 can't display normally.
		 */
		if (vop2->version == VOP_VERSION_RK3528 || vop2->version == VOP_VERSION_RK3562)
			vop2_mask_write(vop2, 0x700, 0x3, 4, 0, 0, true);

		if (vop2->version == VOP_VERSION_RK3576) {
			VOP_CTRL_SET(vop2, rkmmu_v2_en, 0);
			if (vop2->merge_irq == true)
				VOP_CTRL_SET(vop2, vp_intr_merge_en, 1);
			VOP_CTRL_SET(vop2, lut_use_axi1, 0);
		} else if (vop2->version >= VOP_VERSION_RK3572) {
			VOP_CTRL_SET(vop2, rkmmu_v2_en, 1);
			VOP_CTRL_SET(vop2, rkmmu1_v2_en, 1);
			VOP_CTRL_SET(vop2, mmu0_qos_en, 1);
			VOP_CTRL_SET(vop2, mmu0_qos_val, 7);
			VOP_CTRL_SET(vop2, mmu1_qos_en, 1);
			VOP_CTRL_SET(vop2, mmu1_qos_val, 7);

			VOP_CTRL_SET(vop2, dma0_timeout_en, 1);
			VOP_CTRL_SET(vop2, dma0_timeout_cnt, 0x80000);
			VOP_CTRL_SET(vop2, dma1_timeout_en, 1);
			VOP_CTRL_SET(vop2, dma1_timeout_cnt, 0x80000);

			if (vop2->merge_irq == true)
				VOP_CTRL_SET(vop2, vp_intr_merge_en, 1);
			VOP_CTRL_SET(vop2, lut_use_axi1, 0);
		}

		/* disable immediately enable bit for dp */
		VOP_CTRL_SET(vop2, dp0_regdone_imd_en, 0);
		VOP_CTRL_SET(vop2, dp1_regdone_imd_en, 0);
		VOP_CTRL_SET(vop2, dp2_regdone_imd_en, 0);

		/* Set reg done every field for interlace */
		VOP_CTRL_SET(vop2, reg_done_frm, 0);

		VOP_CTRL_SET(vop2, cfg_done_en, 1);
		/*
		 * Disable auto gating, this is a workaround to
		 * avoid display image shift when a window enabled.
		 */
		VOP_CTRL_SET(vop2, auto_gating_en, 0);

		/*
		 * This is a workaround for RK3528/RK3562/RK3576:
		 *
		 * The aclk pre auto gating function may disable the aclk
		 * in some unexpected cases, which detected by hardware
		 * automatically.
		 *
		 * For example, if the above function is enabled, the post
		 * scale function will be affected, resulting in abnormal
		 * display.
		 */
		if (vop2->version == VOP_VERSION_RK3528 || vop2->version == VOP_VERSION_RK3562 ||
		    vop2->version == VOP_VERSION_RK3576)
			VOP_CTRL_SET(vop2, aclk_pre_auto_gating_en, 0);

		/*
		 * Register OVERLAY_LAYER_SEL and OVERLAY_PORT_SEL should take effect immediately,
		 * than windows configuration(CLUSTER/ESMART/SMART) can take effect according the
		 * video port mux configuration as we wished.
		 */
		VOP_CTRL_SET(vop2, ovl_port_mux_cfg_done_imd, 1);
		/*
		 * Let SYS_DSP_INFACE_EN/SYS_DSP_INFACE_CTRL/SYS_DSP_INFACE_POL take effect
		 * immediately.
		 */
		VOP_CTRL_SET(vop2, if_ctrl_cfg_done_imd, 1);
		vop2_layer_map_initial(vop2, current_vp_id);
		vop2_axi_irqs_enable(vop2);
		vop2->is_enabled = true;
	}

	vop2_debug_irq_enable(crtc);

	/*
	 * After vop initialization, keep sw_sharp_enable always on.
	 * Only enable/disable sharp submodule to avoid black screen.
	 */
	if (vp_data->feature & VOP_FEATURE_POST_SHARP && !vp->sharp_disabled &&
	    (vop2->version == VOP_VERSION_RK3576))
		writel(0x1, vop2->sharp_res.regs);
	VOP_MODULE_SET(vop2, vp, post_buf_empty_dsp_vcnt_en, 1);
	if (vop2->data->vp[vp->id].urgency) {
		u8 urgen_thl = vop2->data->vp[vp->id].urgency->urgen_thl;
		u8 urgen_thh = vop2->data->vp[vp->id].urgency->urgen_thh;

		VOP_MODULE_SET(vop2, vp, axi0_port_urgency_en, 1);
		VOP_MODULE_SET(vop2, vp, axi1_port_urgency_en, 1);
		VOP_MODULE_SET(vop2, vp, post_urgency_en, 1);
		VOP_MODULE_SET(vop2, vp, post_urgency_thl, urgen_thl);
		VOP_MODULE_SET(vop2, vp, post_urgency_thh, urgen_thh);
	}

	vop2->enable_count++;

	ret = clk_prepare_enable(vp->dclk);
	if (ret < 0)
		DRM_DEV_ERROR(vop2->dev, "failed to enable dclk for video port%d - %d\n",
			      vp->id, ret);
}

/*
 * The internal PD of VOP2 on rk3588 take effect immediately
 * for power up and take effect by vsync for power down.
 *
 * And the PD_CLUSTER0 is a parent PD of PD_CLUSTER1/2/3,
 * we may have this use case:
 * Cluster0 is attached to VP0 for HDMI output,
 * Cluster1 is attached to VP1 for MIPI DSI,

 * When we enable Cluster1 on VP1, we should enable PD_CLUSTER0 as
 * it is the parent PD, event though HDMI is plugout, VP1 is disabled,
 * the PD of Cluster0 should keep power on.

 * When system go to suspend:
 * (1) Power down PD of Cluster1 before VP1 standby(the power down is take
 *     effect by vsync)
 * (2) Power down PD of Cluster0
 *
 * But we have problem at step (2), Cluster0 is attached to VP0. but VP0
 * is in standby mode, as it is never used or hdmi plugout. So there is
 * no vsync, the power down will never take effect.

 * According to IC designer: We must power down all internal PD of VOP
 * before we power down the global PD_VOP.

 * So we get this workaround:
 * If we found a VP is in standby mode when we want power down a PD is
 * attached to it, we release the VP from standby mode, than it will
 * run a default timing and generate vsync. Than we can power down the
 * PD by this vsync. After all this is done, we standby the VP at last.
 */
static void vop2_power_domain_off_by_disabled_vp(struct vop2_power_domain *pd)
{
	struct vop2_video_port *vp = NULL;
	struct vop2 *vop2 = pd->vop2;
	struct vop2_win *win;
	struct drm_crtc *crtc;
	uint32_t vp_id;
	uint8_t phys_id;
	int ret;

	if (pd->data->id == VOP2_PD_CLUSTER0 || pd->data->id == VOP2_PD_CLUSTER1 ||
	    pd->data->id == VOP2_PD_CLUSTER2 || pd->data->id == VOP2_PD_CLUSTER3 ||
	    pd->data->id == VOP2_PD_CLUSTER || pd->data->id == VOP2_PD_ESMART) {
		uint32_t module_id_mask = pd->data->module_id_mask;
		int i, win_num, temp_vp_id = -1;

		/*
		 * The win attached vp maybe unused, and the disabled vp will not register
		 * crtc, so we need to lool up all win under the pd and check if the win attached
		 * vp has register crtc.
		 * If all the win attached vp is disabled, we set the first win(undter the pd)
		 * attach to the first crtc to make sure the pd can be closed normally.
		 */
		win_num = hweight32(pd->data->module_id_mask);
		for (i = 0; i < win_num; i++) {
			phys_id = ffs(module_id_mask) - 1;
			module_id_mask &= ~BIT(phys_id);
			if (vop2_skip_shared_plane(vop2, phys_id))
				continue;
			win = vop2_find_win_by_phys_id(vop2, phys_id);
			vp_id = ffs(win->vp_mask) - 1;

			drm_for_each_crtc(crtc, vop2->drm_dev) {
				vp = to_vop2_video_port(crtc);
				if (vp_id == vp->id) {
					temp_vp_id = vp_id;
					break;
				}
			}
		}

		/* If can't get the correct vp id, set the first win to the first crtc */
		if (temp_vp_id < 0) {
			phys_id = ffs(pd->data->module_id_mask) - 1;
			crtc = drm_crtc_from_index(vop2->drm_dev, 0);
			vp = to_vop2_video_port(crtc);
			if (phys_id >= ROCKCHIP_MAX_LAYER) {
				DRM_DEV_ERROR(vop2->dev, "unexpected phys_id: %d\n", phys_id);
				return;
			}
			/* Notice: current designed even if the layer cannot reach
			 * the current vp, the pd corresponding to the current layer
			 * can be turned off normally, need note if the design changes for
			 * this part.
			 */
			VOP_CTRL_SET(vop2, win_vp_id[phys_id], vp->id);
			temp_vp_id = vp->id;
		}

		vp_id = temp_vp_id;
		if (vp_id >= ROCKCHIP_MAX_CRTC) {
			DRM_DEV_ERROR(vop2->dev, "unexpected vp%d\n", vp_id);
			return;
		}
		vp = &vop2->vps[vp_id];
	} else {
		DRM_DEV_ERROR(vop2->dev, "unexpected power on pd%d\n", ffs(pd->data->id) - 1);
	}

	if (vp) {
		if (vp->dclk_switch)
			clk_prepare_enable(vp->dclk_switch);
		ret = clk_prepare_enable(vp->dclk);
		if (ret < 0)
			DRM_DEV_ERROR(vop2->dev, "failed to enable dclk for video port%d - %d\n",
				      vp->id, ret);
		crtc = &vp->rockchip_crtc.crtc;
		VOP_MODULE_SET(vop2, vp, standby, 0);
		vop2_power_domain_off(pd);
		vop2_cfg_done(crtc);
		vop2_wait_power_domain_off(pd);

		reinit_completion(&vp->dsp_hold_completion);
		vop2_dsp_hold_valid_irq_enable(crtc);
		VOP_MODULE_SET(vop2, vp, standby, 1);
		ret = wait_for_completion_timeout(&vp->dsp_hold_completion, msecs_to_jiffies(100));
		if (!ret)
			DRM_DEV_INFO(vop2->dev, "wait for vp%d dsp_hold timeout\n", vp->id);

		vop2_dsp_hold_valid_irq_disable(crtc);
		if (vp->dclk_switch)
			clk_disable_unprepare(vp->dclk_switch);
		clk_disable_unprepare(vp->dclk);
	}
}

static void vop2_power_off_all_pd(struct vop2 *vop2)
{
	struct vop2_power_domain *pd, *n;

	/* VOP sub PD will be always on and controlled by SCP */
	if (vop2->shared_mode_res.shared_mode)
		return;

	list_for_each_entry_safe_reverse(pd, n, &vop2->pd_list_head, list) {
		if (vop2_power_domain_status(pd))
			vop2_power_domain_off_by_disabled_vp(pd);
		pd->on = false;
		pd->vp_mask = 0;
	}
}

static bool vop2_check_dovi_core_enabled(int id, u32 valid)
{
	if (valid & (BIT(id - 1)))
		return true;

	return false;
}

/* The dovi always trigger error interrupt, so it's disabled by default */
static void __maybe_unused vop2_enable_dovi_sys_irqs(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	const struct vop_intr *intr = vp_data->intr;
	uint32_t irqs = DOLBY_CORE1_INTR | DOLBY_CORE2_INTR | DOLBY_CORE3_INTR;
	struct vop2_dovi_core *dovi_core;
	int i = 0;

	VOP_INTR_SET_TYPE(vop2, intr, clear, irqs, 1);
	VOP_INTR_SET_TYPE(vop2, intr, enable, irqs, 1);

	for (i = 0; i < vop2_data->dovi->nr_dovi_cores; i++) {
		dovi_core = &vop2->dovi_cores[i];
		/* enable memtadata program error and unmatched frame detect error */
		VOP_MODULE_SET(vop2, dovi_core, interrupt_enable, 3);
	}
}

static int vop2_hdr_get_eotf_by_output_mode(int output_mode)
{
	switch (output_mode) {
	case HDR_HDR10:
		return HDMI_EOTF_SMPTE_ST2084;
	case HDR_HDRVIVID:
		return HDMI_EOTF_HDRVIVID;
	case HDR_HDR10PLUS:
		return HDMI_EOTF_HDR10PLUS;
	case HDR_DOVI:
		return HDMI_EOTF_DOVI;
	case HDR_NONE:
	default:
		return HDMI_EOTF_TRADITIONAL_GAMMA_SDR;
	}
}

static enum vop_hdr_format vop2_eotf_to_hdr_type(int eotf)
{
	switch (eotf) {
	case HDMI_EOTF_SMPTE_ST2084:
		return HDR_HDR10;
	case HDMI_EOTF_BT_2100_HLG:
		return HDR_HLGSTATIC;
	case HDMI_EOTF_HDR10PLUS:
		return HDR_HDR10PLUS;
	case HDMI_EOTF_HDRVIVID:
		return HDR_HDRVIVID;
	case HDMI_EOTF_DOVI:
		return HDR_DOVI;
	default:
		return HDR_NONE;
	}
}

static void vop2_dovi_enable(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	struct vop2_dovi_core *dovi_core;
	struct dovi_regs *dovi_data;
	struct hdr_extend *hdr_data;
	int i = 0;

	if (!vcstate->hdr_ext_data || vp->bypass_mode)
		goto DISABLE_DOVI;

	hdr_data = (struct hdr_extend *)vcstate->hdr_ext_data->data;
	if (!hdr_data || hdr_data->hdr_type != HDR_DOVI)
		goto DISABLE_DOVI;

	dovi_data = &hdr_data->dovi_data;
	for (i = 0; i < vop2_data->dovi->nr_dovi_cores; i++) {
		dovi_core = &vop2->dovi_cores[i];

		if (vop2_check_dovi_core_enabled(dovi_core->id, dovi_data->valid)) {
			VOP_MODULE_SET(vop2, dovi_core, enable, 1);
		} else {
			VOP_MODULE_SET(vop2, dovi_core, enable, 0);
			VOP_MODULE_SET(vop2, dovi_core, lut_update, 0);
			if (dovi_core->id == 2)
				VOP_MODULE_SET(vop2, dovi_core, dly_en, 0);
		}
	}

	vp->dovi_hdr_en = true;
	DRM_DEV_DEBUG(vop2->dev, "vp%d dovi enabled\n", vp->id);

	return;

DISABLE_DOVI:
	if (!vp->dovi_hdr_en)
		return;

	for (i = 0; i < vop2_data->dovi->nr_dovi_cores; i++) {
		dovi_core = &vop2->dovi_cores[i];

		VOP_MODULE_SET(vop2, dovi_core, enable, 0);
		VOP_MODULE_SET(vop2, dovi_core, lut_update, 0);
		if (dovi_core->id == 2)
			VOP_MODULE_SET(vop2, dovi_core, dly_en, 0);
	}
}

static int vop2_dovi_init(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct hdr_extend *hdr_data;
	unsigned long aclk_rate;
	int ret = 0;

	if (!vcstate || !vcstate->hdr_ext_data)
		return 0;

	hdr_data = (struct hdr_extend *)vcstate->hdr_ext_data->data;
	if (!hdr_data || hdr_data->hdr_type != HDR_DOVI)
		return 0;

	aclk_rate = clk_get_rate(vop2->aclk);
	if (!vp->dovi_lut_gem_obj) {
		vp->dovi_lut_gem_obj =
			rockchip_gem_create_object(vop2->drm_dev,
						   VOP2_DOVI_TONE_SCA_AXI_TAB_SIZE * 2,
						   true, 0);

		if (IS_ERR(vp->dovi_lut_gem_obj)) {
			drm_err(vop2, "create dovi lut obj failed\n");
			return 0;
		}
	}

	ret = clk_prepare_enable(vop2->aclk_dovi);
	if (ret < 0)
		drm_err(vop2, "failed to enable aclk_dovi - %d\n", ret);

	ret = clk_set_parent(vop2->aclk, vop2->aclk_div2_src);
	if (ret < 0) {
		drm_err(vop2, "failed to set parent(%s) for %s\n",
			__clk_get_name(vop2->aclk_div2_src),
			__clk_get_name(vop2->aclk));
	}
	clk_set_rate(vop2->aclk_dovi, aclk_rate);
	/* vop2_enable_dovi_sys_irqs(crtc); */

	vp->dovi_hdr_mode = true;
	vop2_dovi_enable(crtc);

	return 0;
}

static void vop2_dovi_pre_disable(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	struct vop2_dovi_core *dovi_core;
	int i;

	if (!vp->dovi_hdr_en)
		return;

	VOP_MODULE_SET(vop2, vp, dp_line_end_mode, 0);
	VOP_MODULE_SET(vop2, vp, dp_bg_bottom_disable, 0);
	VOP_MODULE_SET(vop2, vp, dovi_pre_scan_en, 0);
	for (i = 0; i < vop2_data->dovi->nr_dovi_cores; i++) {
		dovi_core = &vop2->dovi_cores[i];
		VOP_MODULE_SET(vop2, dovi_core, enable, 0);
		VOP_MODULE_SET(vop2, dovi_core, lut_update, 0);
		if (dovi_core->id == 2)
			VOP_MODULE_SET(vop2, dovi_core, dly_en, 0);
	}
	VOP_CTRL_SET(vop2, lut_dma_en, 0);
}

static void vop2_dovi_post_disable(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	int ret;

	if (!vp->dovi_hdr_en)
		return;

	ret = clk_set_parent(vop2->aclk, vop2->aclk_root);
	if (ret < 0)
		drm_err(vop2,
			"failed to set aclk vop parent back to aclk vop root\n");
	clk_disable_unprepare(vop2->aclk_dovi);
	if (vp->dovi_lut_gem_obj)
		rockchip_gem_free_object(&vp->dovi_lut_gem_obj->base);
	vp->dovi_lut_gem_obj = NULL;
	vp->dovi_hdr_mode = false;
	vp->dovi_hdr_en = false;
	vp->dovi_hdr_in = false;

	drm_info(vop2, "vp%d dovi disabled\n", vp->id);
}

static u32 vop2_read_dovi_metadata_copy_finish(struct vop2_dovi_core *dovi_core)
{
	struct vop2 *vop2 = dovi_core->vop2;

	return VOP_MODULE_GET(vop2, dovi_core, metadata_copy_finish);
}

static void vop2_wait_for_dovi_metadata_copy_finish(struct vop2_dovi_core *dovi_core)
{
	struct vop2 *vop2 = dovi_core->vop2;
	bool finish;
	int ret;

	ret = readx_poll_timeout_atomic(vop2_read_dovi_metadata_copy_finish,
					dovi_core, finish, finish == true,
					VOP2_READ_POLL_DELAY_US, 10 * 1000);
	if (ret)
		DRM_DEV_DEBUG(vop2->dev, "Wait dovi%d metadata copy finish timeout: 0x%x\n",
			      dovi_core->id, vop2_readl(vop2, dovi_core->regs->metadata_copy_finish.offset));
}


static u32 vop2_read_dovi_core_enable(struct vop2_dovi_core *dovi_core)
{
	struct vop2 *vop2 = dovi_core->vop2;

	return VOP_MODULE_GET(vop2, dovi_core, enable);
}

static void vop2_wait_for_dovi_core_enabled(struct vop2_dovi_core *dovi_core)
{
	struct vop2 *vop2 = dovi_core->vop2;
	bool enable;
	int ret;

	ret = readx_poll_timeout_atomic(vop2_read_dovi_core_enable,
					dovi_core, enable, enable == true,
					VOP2_READ_POLL_DELAY_US, 10 * 1000);
	if (ret)
		DRM_DEV_DEBUG(vop2->dev, "Wait dovi%d core enable timeout: 0x%x\n",
			      dovi_core->id, vop2_readl(vop2, dovi_core->regs->enable.offset));
}

static void vop2_load_dovi_coe_table(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct dovi_regs *dovi_reg_data;
	struct hdr_extend *hdr_data;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_dovi_core_data *dovi_core_data;
	struct vop2_dovi_core *dovi_core;
	u32 *dovi_lut_kvaddr;
	dma_addr_t dovi_lut_mst;
	int i = 0, j = 0;
	u32 offset = vp->rockchip_crtc.frame_count % 2 ? 0 : VOP2_DOVI_TONE_SCA_AXI_TAB_SIZE;

	if (!vop2_is_dovi_mode(vp))
		return;

	if (!vcstate->hdr_ext_data)
		return;

	hdr_data = (struct hdr_extend *)vcstate->hdr_ext_data->data;
	dovi_reg_data = &hdr_data->dovi_data;
	vcstate->eotf = vop2_hdr_get_eotf_by_output_mode(dovi_reg_data->output_mode);
	/*
	 * VP hdr type initial value is according to vcstate->eotf
	 * which comes from display interface. Different hdr types
	 * may use the same eotf such as hdr10+ bypass, hdr10 bypass
	 * or hdr10+ to hdr10 are all use ST2084 eotf, so a more detailed
	 * assessment will be needed based on the actual situation.
	 */
	vcstate->hdr_type = vop2_eotf_to_hdr_type(vcstate->eotf);

	for (i = 0; i < vop2_data->dovi->nr_dovi_cores; i++) {
		dovi_core = &vop2->dovi_cores[i];

		if (!vop2_check_dovi_core_enabled(dovi_core->id, dovi_reg_data->valid))
			continue;

		vop2_wait_for_dovi_core_enabled(dovi_core);
		/*
		 * The metadata_copy_finish maybe cleared by vop2_dovi_hanle_irqs,
		 * but vop2_dovi_hanle_irqs is disabled now.
		 */
		vop2_wait_for_dovi_metadata_copy_finish(dovi_core);
		VOP_MODULE_SET(vop2, dovi_core, metadata_copy_finish, 1);
	}

	dovi_lut_kvaddr = (u32 *)vp->dovi_lut_gem_obj->kvaddr + offset / 4;
	memcpy(dovi_lut_kvaddr, &dovi_reg_data->core1_lut, VOP2_DOVI_CORE1_LUT_SIZE);
	dovi_lut_kvaddr += VOP2_DOVI_CORE1_LUT_SIZE / 4;
	memcpy(dovi_lut_kvaddr, &dovi_reg_data->core2_lut, VOP2_DOVI_CORE1_LUT_SIZE);

	dovi_lut_mst = vp->dovi_lut_gem_obj->dma_addr + offset;
	for (i = 0; i < vop2_data->dovi->nr_dovi_cores; i++) {
		dovi_core = &vop2->dovi_cores[i];

		if (!vop2_check_dovi_core_enabled(dovi_core->id, dovi_reg_data->valid))
			continue;

		if (dovi_core->id == 1)
			VOP_MODULE_SET64(vop2, dovi_core, lut_mst, dovi_lut_mst);

		if (dovi_core->id == 2)
			VOP_MODULE_SET64(vop2, dovi_core, lut_mst,
					 dovi_lut_mst + VOP2_DOVI_CORE1_LUT_SIZE);
	}

	VOP_CTRL_SET(vop2, lut_dma_en, 1);

	for (i = 0; i < vop2_data->dovi->nr_dovi_cores; i++) {
		dovi_core = &vop2->dovi_cores[i];

		if (!vop2_check_dovi_core_enabled(dovi_core->id, dovi_reg_data->valid))
			continue;

		VOP_MODULE_SET(vop2, dovi_core, lut_update, 1);
	}

	for (i = 0; i < vop2_data->dovi->nr_dovi_cores; i++) {
		u32 *core_data = NULL;
		int size;
		int offset;

		dovi_core_data = &vop2_data->dovi->dovi_core_data[i];
		dovi_core = &vop2->dovi_cores[i];

		if (!vop2_check_dovi_core_enabled(dovi_core->id, dovi_reg_data->valid))
			continue;

		if (dovi_core->id == 1) {
			core_data = (u32 *)&dovi_reg_data->core1;
			offset = dovi_core_data->srange_offset_from_core >> 2;
			size = DOVI_CORE1_SIZE - offset;
		} else if (dovi_core->id == 2) {
			core_data = (u32 *)&dovi_reg_data->core2;
			offset = dovi_core_data->srange_offset_from_core >> 2;
			size = DOVI_CORE2_SIZE - offset;
			size -= 2; /* core2 last 2 word is reserved */
		} else if (dovi_core->id == 3) {
			core_data = (u32 *)&dovi_reg_data->core3;
			offset = dovi_core_data->srange_offset_from_core >> 2;
			size = DOVI_CORE3_SIZE - offset;
		}

		if (!core_data)
			continue;

		VOP_MODULE_SET(vop2, dovi_core, metadata_program_st, 1);
		vop2_writel(vop2, dovi_core_data->ctrl_offset, core_data[1]);
		/* write regs start from SRANGE_REGISTER */
		core_data += offset;
		for (j = 0; j < size; j++)
			vop2_writel(vop2, dovi_core_data->srange_offset + (j << 2), *(core_data++));
		VOP_MODULE_SET(vop2, dovi_core, metadata_program_end, 1);

		if (dovi_core->id == 2) {
			if (dovi_reg_data->input_mode != HDR_DOVI)
				VOP_MODULE_SET(vop2, dovi_core, dly_en, 1);
			else
				VOP_MODULE_SET(vop2, dovi_core, dly_en, 0);
		}
	}
}

static void vop2_dovi_mode_config(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	struct drm_display_mode *adjusted_mode = &crtc->state->adjusted_mode;
	u16 hsync_len = (adjusted_mode->crtc_hsync_end - adjusted_mode->crtc_hsync_start) >> 1;
	u16 hdisplay = (adjusted_mode->crtc_hdisplay) >> 1;
	u16 hact_st = (adjusted_mode->crtc_htotal - adjusted_mode->crtc_hsync_start) >> 1;
	u16 hact_end = hact_st + hdisplay;
	u16 hfp = (adjusted_mode->crtc_hsync_start - adjusted_mode->crtc_hdisplay) >> 1;
	u16 htotal;

	u16 vdisplay = adjusted_mode->crtc_vdisplay;
	u16 vtotal = adjusted_mode->crtc_vtotal;
	u16 vsync_len = adjusted_mode->crtc_vsync_end - adjusted_mode->crtc_vsync_start;
	u16 vact_st = adjusted_mode->crtc_vtotal - adjusted_mode->crtc_vsync_start;
	u16 vact_end = vact_st + vdisplay;
	u32 val = 0;
	int dovi_max_delay = vp->dovi_hdr_in ?
			vop2_data->dovi->dovi_max_delay[0] : vop2_data->dovi->dovi_max_delay[1];

	if (!vop2_is_dovi_mode(vp)) {
		VOP_MODULE_SET(vop2, vp, dovi_pre_scan_en, 0);
		return;
	}

	hact_end = hact_end + dovi_max_delay;
	val = hact_st << 16 | hact_end;
	VOP_MODULE_SET(vop2, vp, pre_scan_htiming1, val);

	hfp = hfp >= 20 ? hfp : 20;
	htotal = hact_end + hfp;
	val = htotal << 16 | hsync_len;
	VOP_MODULE_SET(vop2, vp, pre_scan_htiming, val);

	val = vtotal << 16 | vsync_len;
	VOP_MODULE_SET(vop2, vp, pre_scan_htiming2, val);

	val = vact_st << 16 | vact_end;
	VOP_MODULE_SET(vop2, vp, pre_scan_htiming3, val);

	VOP_MODULE_SET(vop2, vp, dovi_pre_scan_en, 1);
}

static void vop2_disable(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;

	clk_disable_unprepare(vp->dclk);
	if (vp->dclk_switch_enabled) {
		vp->dclk_switch_enabled = false;
		clk_disable_unprepare(vp->dclk_switch);
	}

	if (--vop2->enable_count > 0)
		return;

	/* Disable axi irq when all vp is disabled */
	vop2_axi_disable_irqs(vop2);

	if (vop2->is_iommu_enabled) {
		/*
		 * vop2 standby complete, so iommu detach is safe.
		 */
		VOP_CTRL_SET(vop2, dma_stop, 1);
		if (vop2->aclk_mode_rate[ROCKCHIP_VOP_ACLK_RESET_MODE] &&
		    clk_get_rate(vop2->aclk) > vop2->aclk_mode_rate[ROCKCHIP_VOP_ACLK_RESET_MODE])
			vop2_set_aclk_rate(crtc, ROCKCHIP_VOP_ACLK_RESET_MODE, NULL);
		rockchip_drm_dma_detach_device(vop2->drm_dev, vop2->dev);
		vop2->is_iommu_enabled = false;
		vop2->iommu_fault_in_progress = false;
		/*
		 * Reset fault handler rate limit state, so that we can
		 * immediately report the error event again if an error occurs
		 * shortly after the recovery(Disable then enable) process done.
		 */
		rockchip_drm_reset_iommu_fault_handler_rate_limit();
		vop2_reset_post_buf_empty_handler_rate_limit(vop2);
	}
	if (vop2->version == VOP_VERSION_RK3588 || vop2->version == VOP_VERSION_RK3576)
		vop2_power_off_all_pd(vop2);
	else if (vop2->version == VOP_VERSION_RK3572)
		vop2->cluster_once_enabled = false;

	/*
	 * Reset AXI to get a clean state, which is conducive to recovering
	 * from exceptions when enable at next time(such as iommu page fault)
	 */
	vop2_clk_reset(vop2->axi_rst);

	vop2->is_enabled = false;
	pm_runtime_put_sync(vop2->dev);

	clk_disable_unprepare(vop2->pclk);
	clk_disable_unprepare(vop2->aclk);
	clk_disable_unprepare(vop2->hclk);
}

static void vop2_crtc_disable_dsc(struct vop2 *vop2, u8 dsc_id)
{
	struct vop2_dsc *dsc = &vop2->dscs[dsc_id];

	VOP_MODULE_SET(vop2, dsc, dsc_mer, 1);
	VOP_MODULE_SET(vop2, dsc, dsc_interface_mode, 0);
	VOP_MODULE_SET(vop2, dsc, dsc_en, 0);
	VOP_MODULE_SET(vop2, dsc, rst_deassert, 0);
}

static u32 vop2_get_hdmi_tmds_rate(struct rockchip_crtc_state *vcstate, u32 rate)
{
	switch (vcstate->bus_format) {
	case MEDIA_BUS_FMT_RGB888_1X24:
	case MEDIA_BUS_FMT_YUV8_1X24:
	case MEDIA_BUS_FMT_YUYV8_1X16:
	case MEDIA_BUS_FMT_YUYV10_1X20:
		return rate;
	case MEDIA_BUS_FMT_YUV10_1X30:
	case MEDIA_BUS_FMT_RGB101010_1X30:
		return rate * 10 / 8;
	case MEDIA_BUS_FMT_UYYVYY8_0_5X24:
		return rate / 2;
	case MEDIA_BUS_FMT_UYYVYY10_0_5X30:
		return rate * 5 / 8;
	default:
		DRM_ERROR("hdmi can't support bus_format:0x%x\n", vcstate->bus_format);
		return rate;
	}
}

/*
 * When hdmi output 4K60 RGB/YUV444 10-bit, although the pixel clock
 * does not exceed 600 MHz, the tmds rate is 742.5 MHz. In this case,
 * hdmi must use frl mode, and the parent clock of dclk cannot use
 * hdmi phy pll, but must use the cru pll.
 */
static bool vop2_is_dclk_switch_to_cru_pll(struct vop2 *vop2, struct rockchip_crtc_state *vcstate,
					   u32 dclk_rate)
{
	if (dclk_rate > VOP2_MAX_DCLK_RATE)
		return true;

	/*
	 * On the RK3572, when the HDMI outputs 4K60 YUV420, clock
	 * frequency provided by HDMI PHY PLL to VOP is only 297 MHz.
	 * However, the required DCLK frequency for VOP in this scenario
	 * is 594 MHz, which HDMI PHY PLL cannot meet. Therefore,
	 * the DCLK clock source must be switched to CRU PLL.
	 */
	if (vop2->version == VOP_VERSION_RK3572 &&
	    vcstate->output_mode == ROCKCHIP_OUT_MODE_YUV420)
		return true;

	if (vop2_get_hdmi_tmds_rate(vcstate, dclk_rate) <= VOP2_MAX_DCLK_RATE)
		return false;

	return true;
}

static struct vop2_clk *vop2_clk_get(struct vop2 *vop2, const char *name)
{
	struct vop2_clk *clk, *n;

	if (!name)
		return NULL;

	list_for_each_entry_safe(clk, n, &vop2->clk_list_head, list) {
		if (!strcmp(clk_hw_get_name(&clk->hw), name))
			return clk;
	}

	return NULL;
}

static void vop2_clk_set_parent(struct clk *clk, struct clk *parent)
{
	int ret = 0;

	if (parent)
		ret = clk_set_parent(clk, parent);
	if (ret < 0)
		DRM_WARN("failed to set %s as parent for %s\n",
			 __clk_get_name(parent), __clk_get_name(clk));
}

static int vop2_extend_clk_init(struct vop2 *vop2)
{
	const char * const extend_clk_name[] = {
		"hdmi0_phy_pll", "hdmi1_phy_pll"};
	struct drm_device *drm_dev = vop2->drm_dev;
	struct clk *clk;
	struct vop2_extend_pll *extend_pll;
	int i;

	INIT_LIST_HEAD(&vop2->extend_clk_list_head);

	if (vop2->version != VOP_VERSION_RK3588 &&
	    vop2->version != VOP_VERSION_RK3576 &&
	    vop2->version != VOP_VERSION_RK3572)
		return 0;

	for (i = 0; i < ARRAY_SIZE(extend_clk_name); i++) {
		clk = devm_clk_get_optional(drm_dev->dev, extend_clk_name[i]);
		if (IS_ERR(clk)) {
			dev_warn(drm_dev->dev, "failed to get %s: %ld\n",
				 extend_clk_name[i], PTR_ERR(clk));
			continue;
		}

		if (!clk)
			continue;

		extend_pll = devm_kzalloc(drm_dev->dev, sizeof(*extend_pll), GFP_KERNEL);
		if (!extend_pll)
			return -ENOMEM;

		extend_pll->clk = clk;
		extend_pll->vp_mask = 0;
		strscpy_pad(extend_pll->clk_name, extend_clk_name[i], sizeof(extend_pll->clk_name));
		list_add_tail(&extend_pll->list, &vop2->extend_clk_list_head);
	}

	return 0;
}

static struct vop2_extend_pll *vop2_extend_clk_find_by_name(struct vop2 *vop2, char *clk_name)
{
	struct vop2_extend_pll *extend_pll;

	list_for_each_entry(extend_pll, &vop2->extend_clk_list_head, list) {
		if (!strcmp(extend_pll->clk_name, clk_name))
			return extend_pll;
	}

	return NULL;
}

static int vop2_extend_clk_switch_pll(struct vop2 *vop2, struct vop2_extend_pll *src,
				      struct vop2_extend_pll *dst)
{
	struct vop2_clk *dclk;
	u32 vp_mask;
	int i = 0;
	char clk_name[32];

	if (!src->vp_mask)
		return -EINVAL;

	if (dst->vp_mask)
		return -EBUSY;

	vp_mask = src->vp_mask;

	while (vp_mask) {
		if ((BIT(i) & src->vp_mask)) {
			snprintf(clk_name, sizeof(clk_name), "dclk%d", i);
			dclk = vop2_clk_get(vop2, clk_name);
			clk_set_rate(dst->clk, dclk->rate);
			vop2_clk_set_parent(vop2->vps[i].dclk, dst->clk);
			src->vp_mask &= ~BIT(i);
			dst->vp_mask |= BIT(i);
		}
		i++;
		vp_mask  = vp_mask >> 1;
	}

	return 0;
}

static inline int vop2_extend_clk_get_vp_id(struct vop2_extend_pll *ext_pll)
{
	return ffs(ext_pll->vp_mask) - 1;
}

/*
 * Here are 2 hdmi phy pll can use for video port dclk. The strategies of how to use hdmi phy pll
 * as follow:
 *
 * 1. hdmi phy pll can be used for video port0/1/2 when output format under 4K@60Hz;
 *
 * 2. When a video port connect both hdmi0 and hdmi1(may also connect other output interface),
 *    it must hold the hdmi0 and hdmi1 phy pll, and other video port can't use it. if request dclk
 *    is under 4K@60Hz, set the video port dlk parent as hdmi0 phy pll.if hdmi0 or hdmi1 phy pll
 *    is used by other video port, report a error.
 *
 * 3. When a video port(A) connect hdmi0(may also connect other output interface but not hdmi1),
 *    it must hold the hdmi0 phy pll, and other video port can't use it. If both hdmi0 and hdmi1
 *    phy pll is used by other video port, report a error. If hdmi0 phy pll is used by another
 *    video port(B) and hdmi1 phy pll is free, set hdmi1 phy pll as video port(B) dclk parent and
 *    video port(A) hold hdmi0 phy pll. If hdmi0 phy pll is free, video port(A) hold hdmi0 pll.If
 *    video port(A) hold hdmi0 phy pll and request dclk is under 4k@60Hz, set hdmi0 phy pll as
 *    video port(A) dclk parent.
 *
 * 4. When a video port(A) connect hdmi1(may also connect other output interface but not hdmi0),
 *    it must hold the hdmi1 phy pll, and other video port can't use it. If both hdmi0 and hdmi1
 *    phy pll is used by other video port, report a error. If hdmi1 phy pll is used by another
 *    video port(B) and hdmi0 phy pll is free, set hdmi0 phy pll as video port(B) dclk parent and
 *    video port(A) hold hdmi1 phy pll. If hdmi1 phy pll is free, video port(A) hold hdmi1 pll. If
 *    video port(A) hold hdmi1 phy pll and request dclk is under 4k@60Hz, set hdmi1 phy pll as
 *    video port(A) dclk parent.
 *
 * 5. When a video port connect dp(0, 1, or both, may also connect other output type but not hdmi0
 *    and hdmi1). If the request dclk is higher than 4K@60Hz or video port id is 2, do nothing.
 *    Otherwise get a free hdmi phy pll as video port dclk parent. If no free hdmi phy pll can be
 *    get, report a error.
 */

static int vop2_clk_set_parent_extend(struct vop2_video_port *vp,
				      struct rockchip_crtc_state *vcstate, bool enable)
{
	struct vop2 *vop2 = vp->vop2;
	struct vop2_extend_pll *hdmi0_phy_pll, *hdmi1_phy_pll;
	struct drm_crtc *crtc = &vp->rockchip_crtc.crtc;
	struct drm_display_mode *adjusted_mode = &crtc->state->adjusted_mode;

	if (list_empty(&vop2->extend_clk_list_head))
		return 0;

	hdmi0_phy_pll = vop2_extend_clk_find_by_name(vop2, "hdmi0_phy_pll");
	hdmi1_phy_pll = vop2_extend_clk_find_by_name(vop2, "hdmi1_phy_pll");

	if (hdmi0_phy_pll)
		clk_get_rate(hdmi0_phy_pll->clk);
	if (hdmi1_phy_pll)
		clk_get_rate(hdmi1_phy_pll->clk);

	if ((!hdmi0_phy_pll && !hdmi1_phy_pll) ||
	    ((vcstate->output_if & VOP_OUTPUT_IF_HDMI0) && !hdmi0_phy_pll) ||
	    ((vcstate->output_if & VOP_OUTPUT_IF_HDMI1) && !hdmi1_phy_pll))
		return 0;

	if (enable) {
		if ((vcstate->output_if & VOP_OUTPUT_IF_HDMI0) &&
		    (vcstate->output_if & VOP_OUTPUT_IF_HDMI1)) {
			if (hdmi0_phy_pll->vp_mask) {
				DRM_ERROR("hdmi0 phy pll is used by vp%d\n",
					  vop2_extend_clk_get_vp_id(hdmi0_phy_pll));
				return -EBUSY;
			}

			if (hdmi1_phy_pll->vp_mask) {
				DRM_ERROR("hdmi1 phy pll is used by vp%d\n",
					  vop2_extend_clk_get_vp_id(hdmi1_phy_pll));
				return -EBUSY;
			}

			if (vop2_is_dclk_switch_to_cru_pll(vop2, vcstate,
							   adjusted_mode->crtc_clock))
				vop2_clk_set_parent(vp->dclk, vp->dclk_parent);
			else
				vop2_clk_set_parent(vp->dclk, hdmi0_phy_pll->clk);

			hdmi0_phy_pll->vp_mask |= BIT(vp->id);
			hdmi1_phy_pll->vp_mask |= BIT(vp->id);
		} else if ((vcstate->output_if & VOP_OUTPUT_IF_HDMI0) &&
			   !(vcstate->output_if & VOP_OUTPUT_IF_HDMI1)) {
			if (hdmi0_phy_pll->vp_mask) {
				if (hdmi1_phy_pll) {
					if (hdmi1_phy_pll->vp_mask) {
						DRM_ERROR("hdmi0: phy pll is used by vp%d:vp%d\n",
							  vop2_extend_clk_get_vp_id(hdmi0_phy_pll),
							  vop2_extend_clk_get_vp_id(hdmi1_phy_pll));
						return -EBUSY;
					}

					vop2_extend_clk_switch_pll(vop2, hdmi0_phy_pll,
								   hdmi1_phy_pll);
				} else {
					DRM_ERROR("hdmi0: phy pll is used by vp%d\n",
						  vop2_extend_clk_get_vp_id(hdmi0_phy_pll));
					return -EBUSY;
				}
			}

			if (vop2_is_dclk_switch_to_cru_pll(vop2, vcstate,
							   adjusted_mode->crtc_clock))
				vop2_clk_set_parent(vp->dclk, vp->dclk_parent);
			else
				vop2_clk_set_parent(vp->dclk, hdmi0_phy_pll->clk);

			hdmi0_phy_pll->vp_mask |= BIT(vp->id);
		} else if (!(vcstate->output_if & VOP_OUTPUT_IF_HDMI0) &&
			   (vcstate->output_if & VOP_OUTPUT_IF_HDMI1)) {
			if (hdmi1_phy_pll->vp_mask) {
				if (hdmi0_phy_pll) {
					if (hdmi0_phy_pll->vp_mask) {
						DRM_ERROR("hdmi1: phy pll is used by vp%d:vp%d\n",
							  vop2_extend_clk_get_vp_id(hdmi0_phy_pll),
							  vop2_extend_clk_get_vp_id(hdmi1_phy_pll));
						return -EBUSY;
					}

					vop2_extend_clk_switch_pll(vop2, hdmi1_phy_pll,
								   hdmi0_phy_pll);
				} else {
					DRM_ERROR("hdmi1: phy pll is used by vp%d\n",
						  vop2_extend_clk_get_vp_id(hdmi1_phy_pll));
					return -EBUSY;
				}
			}

			if (vop2_is_dclk_switch_to_cru_pll(vop2, vcstate,
							   adjusted_mode->crtc_clock))
				vop2_clk_set_parent(vp->dclk, vp->dclk_parent);
			else
				vop2_clk_set_parent(vp->dclk, hdmi1_phy_pll->clk);

			hdmi1_phy_pll->vp_mask |= BIT(vp->id);
		} else if (output_if_is_dp(vcstate->output_if)) {
			struct clk_hw *hw;
			struct clk_hw *p_hw;
			const char *name;

			if (!vop2->extend_phy_pll_shared_mode)
				return 0;

			hw = __clk_get_hw(vp->dclk_parent);
			if (!hw)
				return -EINVAL;
			p_hw = clk_hw_get_parent(hw);
			if (!p_hw)
				return -EINVAL;
			name = clk_hw_get_name(p_hw);
			/*
			 * For RK3588, if DP attached vp dclk parent is from v0pll, current vp
			 * no need to use hdmi phy pll;
			 * For RK3576, if DP attached vp dclk parent is from vpll, current vp
			 * no need to use hdmi phy pll;
			 */
			if ((vop2->version == VOP_VERSION_RK3576 && !strcmp(name, "vpll")) ||
			    (vop2->version == VOP_VERSION_RK3588 && !strcmp(name, "v0pll"))) {
				vop2_clk_set_parent(vp->dclk, vp->dclk_parent);
				return 0;
			}

			if (hdmi0_phy_pll && !hdmi0_phy_pll->vp_mask) {
				vop2_clk_set_parent(vp->dclk, hdmi0_phy_pll->clk);
				hdmi0_phy_pll->vp_mask |= BIT(vp->id);
			} else if (hdmi1_phy_pll && !hdmi1_phy_pll->vp_mask) {
				vop2_clk_set_parent(vp->dclk, hdmi1_phy_pll->clk);
				hdmi1_phy_pll->vp_mask |= BIT(vp->id);
			} else {
				vop2_clk_set_parent(vp->dclk, vp->dclk_parent);
				DRM_INFO("No free hdmi phy pll for DP, use default parent\n");
			}
		}
	} else {
		struct clk *parent;
		bool parent_is_hdmi_phy;
		int ret;

		parent = clk_get_parent(vp->dclk);
		parent_is_hdmi_phy =
			hdmi0_phy_pll && clk_is_match(parent, hdmi0_phy_pll->clk);
		parent_is_hdmi_phy |=
			hdmi1_phy_pll && clk_is_match(parent, hdmi1_phy_pll->clk);

		if (parent_is_hdmi_phy && vp->dclk_parent) {
			ret = clk_set_parent(vp->dclk, vp->dclk_parent);
			if (ret) {
				DRM_WARN("failed to switch vp%d dclk to default parent: %d\n",
					 vp->id, ret);
				return ret;
			}
		}

		if (hdmi0_phy_pll && (BIT(vp->id) & hdmi0_phy_pll->vp_mask))
			hdmi0_phy_pll->vp_mask &= ~BIT(vp->id);

		if (hdmi1_phy_pll && (BIT(vp->id) & hdmi1_phy_pll->vp_mask))
			hdmi1_phy_pll->vp_mask &= ~BIT(vp->id);
	}

	return 0;
}

static void vop2_crtc_wins_switch_for_psr(struct drm_crtc *crtc, bool enable)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct vop2_win *win;
	struct vop2_win *sub_win;
	unsigned long enabled_win_mask = vp->enabled_win_mask;
	u32 phys_id;
	int i = 0;

	for_each_set_bit(phys_id, &enabled_win_mask, ROCKCHIP_MAX_LAYER) {
		win = vop2_find_win_by_phys_id(vop2, phys_id);
		VOP_WIN_SET(vop2, win, enable, enable);
		if (win->feature & WIN_FEATURE_CLUSTER_MAIN) {
			if (win->two_win_mode) {
				for (i = 0; i < vop2->registered_num_wins; i++) {
					sub_win = &vop2->win[i];

					if ((sub_win->phys_id == win->phys_id) &&
					    (sub_win->feature & WIN_FEATURE_CLUSTER_SUB))
						VOP_WIN_SET(vop2, sub_win, enable, enable);
				}
			}
			VOP_CLUSTER_SET(vop2, win, enable, enable);
		}
	}

	vop2_cfg_done(crtc);
	vop2_wait_for_fs_by_done_bit_status(vp);
}

static void vop2_crtc_atomic_enter_psr(struct drm_crtc *crtc, struct drm_crtc_state *old_state)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;

	/*
	 * For mcu interface, if mcu_hold_mode is enabled, the wins will stop
	 * accessing DDR and the interface will also stop output.
	 *
	 * In addition, the regs operations related to disabling wins will not
	 * take effect when the mcu_hold_mode is enabled.
	 */
	if (vp->mcu_timing.mcu_pix_total)
		VOP_MODULE_SET(vop2, vp, mcu_hold_mode, 1);
	else
		vop2_crtc_wins_switch_for_psr(crtc, false);

	if (hweight8(vop2->active_vp_mask) == 1) {
		u32 adjust_aclk_rate = 0;
		u32 htotal = (VOP_MODULE_GET(vop2, vp, htotal_pw) >> 16) & 0xffff;
		u32 pre_scan_dly = VOP_MODULE_GET(vop2, vp, pre_scan_htiming);
		u32 pre_scan_hblank = pre_scan_dly & 0x1fff;
		u32 pre_scan_hactive = (pre_scan_dly >> 16) & 0x1fff;
		u32 dclk_rate = crtc->state->adjusted_mode.crtc_clock / 1000;
		/**
		 * (pre_scan_hblank + pre_scan_hactive) x aclk_margin / adjust_aclk_rate = hotal / dclk_rate
		 * aclk_margin = 1.2, so
		 * adjust_aclk_rate = (pre_scan_hblank + pre_scan_hactive) x 1.2 * aclk_margin / htotal
		 */

		adjust_aclk_rate = (pre_scan_hblank + pre_scan_hactive) * dclk_rate * 12 / 10 / htotal;

		vop2->aclk_current_freq = clk_get_rate(vop2->aclk);
		clk_set_rate(vop2->aclk, adjust_aclk_rate * 1000000L);
		vop2->aclk_rate_reset = true;
	}
}

static void vop2_crtc_atomic_exit_psr(struct drm_crtc *crtc, struct drm_crtc_state *old_state)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;

	if (vop2->aclk_rate_reset)
		clk_set_rate(vop2->aclk, vop2->aclk_current_freq);
	vop2->aclk_rate_reset = false;

	/*
	 * For mcu interface, if mcu_hold_mode is disabled, the wins will
	 * resume accessing DDR and the interface will also return to work.
	 */
	if (vp->mcu_timing.mcu_pix_total)
		VOP_MODULE_SET(vop2, vp, mcu_hold_mode, 0);
	else
		vop2_crtc_wins_switch_for_psr(crtc, true);
}

static void vop2_crtc_disable_irqs(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	const struct vop_intr *intr = vp_data->intr;
	uint32_t irqs = POST_BUF_EMPTY_INTR | FS_FIELD_INTR | LINE_FLAG_INTR | LINE_FLAG1_INTR;

	VOP_INTR_SET_TYPE(vop2, intr, clear, irqs, 1);
	VOP_INTR_SET_TYPE(vop2, intr, enable, irqs, 0);
}

static void vop2_crtc_atomic_disable(struct drm_crtc *crtc,
				     struct drm_atomic_state *state)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct drm_crtc_state *new_cstate = drm_atomic_get_new_crtc_state(state, crtc);
	struct drm_crtc_state *old_cstate = drm_atomic_get_old_crtc_state(state, crtc);
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(new_cstate);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_video_port_data *vp_data = &vop2->data->vp[vp->id];
	struct vop2_video_port *splice_vp = &vop2->vps[vp_data->splice_vp_id];
	bool dual_channel = !!(vcstate->output_flags & ROCKCHIP_OUTPUT_DUAL_CHANNEL_LEFT_RIGHT_MODE);
	int ret;

	WARN_ON(vp->event);

	if (crtc->state->self_refresh_active) {
		vop2_crtc_atomic_enter_psr(crtc, old_cstate);
		goto out;
	}

	/*
	 * Usperspace not commit new frame for long time will triggle driver enter
	 * psr mode, If userspace directly close display at next time and without
	 * any new frame commit, driver will not exit psr, at this case we need to
	 * recover aclk here.
	 */
	if (vop2->aclk_rate_reset) {
		clk_set_rate(vop2->aclk, vop2->aclk_current_freq);
		vop2->aclk_rate_reset = false;
	}

	vop2_lock(vop2);
	DRM_DEV_INFO(vop2->dev, "Crtc atomic disable vp%d\n", vp->id);
	VOP_MODULE_SET(vop2, vp, almost_full_or_en, 0);
	VOP_MODULE_SET(vop2, vp, line_flag_or_en, 0);
	drm_crtc_vblank_off(crtc);
	if (vop2->dscs[vcstate->dsc_id].enabled &&
	    vop2->dscs[vcstate->dsc_id].attach_vp_id == vp->id &&
	    vop2->data->nr_dscs) {
		if (dual_channel) {
			vop2_crtc_disable_dsc(vop2, 0);
			vop2_crtc_disable_dsc(vop2, 1);
		} else {
			vop2_crtc_disable_dsc(vop2, vcstate->dsc_id);
		}
	}

	if (vp->cubic_lut) {
		VOP_MODULE_SET(vop2, vp, cubic_lut_update_en, 0);
		VOP_MODULE_SET(vop2, vp, cubic_lut_en, 0);
	}

	if (vp_data->feature & VOP_FEATURE_DYNAMIC_METADATA_EMP)
		VOP_CTRL_SET(vop2, metadata_lut_en, 0);

	if (vp_data->feature & VOP_FEATURE_VIVID_HDR)
		VOP_MODULE_SET(vop2, vp, hdr_lut_update_en, 0);
	if (vp_data->feature & VOP_FEATURE_POST_SHARP) {
		writel(0, vop2->sharp_res.regs);
		vcstate->sharp_en = false;
	}
	vop2_dovi_pre_disable(crtc);
	vop2_disable_all_planes_for_crtc(crtc);

	if (vop2->dscs[vcstate->dsc_id].enabled &&
	    vop2->dscs[vcstate->dsc_id].attach_vp_id == vp->id &&
	    vop2->data->nr_dscs && vop2->dscs[vcstate->dsc_id].pd) {
		if (dual_channel) {
			vop2_power_domain_put(vop2->dscs[0].pd);
			vop2_power_domain_put(vop2->dscs[1].pd);
			vop2_wait_power_domain_off(vop2->dscs[0].pd);
			vop2_wait_power_domain_off(vop2->dscs[1].pd);
			vop2->dscs[0].pd->vp_mask = 0;
			vop2->dscs[1].pd->vp_mask = 0;
			vop2->dscs[0].attach_vp_id = -1;
			vop2->dscs[1].attach_vp_id = -1;
		} else {
			vop2_power_domain_put_sync(vop2->dscs[vcstate->dsc_id].pd);
			vop2->dscs[vcstate->dsc_id].pd->vp_mask = 0;
			vop2->dscs[vcstate->dsc_id].attach_vp_id = -1;
		}
		vop2->dscs[vcstate->dsc_id].enabled = false;
		vcstate->dsc_enable = false;
	}

	/*
	 * Quiesce the region CRC block before the video port stops scanning,
	 * so no stale mismatch/freeze interrupt fires on a disabled CRTC.
	 * Keep crc_active/crc_source_win so the block can be re-armed on enable.
	 */
	if (vop2->data->crc_region_nr && vp->crc_active)
		vop2_crc_disable(vp);

	/*
	 * Mark the CRC block inaccessible before the power-down below
	 * (vop2_disable() -> pm_runtime_put_sync()): debugfs writers read
	 * crtc->state->active without any lock shared with this path, so
	 * vop2_crc_config()/vop2_crc_disable() fence on this flag instead.
	 * Cleared after the quiesce above so the block is still disarmed
	 * while the VOP is powered; the PSR enter path returns before this
	 * point and keeps the VOP (and the flag) alive.
	 */
	if (vop2->data->crc_region_nr)
		vop2_crc_set_vop_enabled(vp, false);

	if (vp->output_if & VOP_OUTPUT_IF_eDP0) {
		VOP_GRF_SET(vop2, grf, grf_edp0_en, 0);
		VOP_CTRL_SET(vop2, edp0_data1_sel, 0);
	}

	if (vp->output_if & VOP_OUTPUT_IF_eDP1) {
		VOP_GRF_SET(vop2, grf, grf_edp1_en, 0);
		if (dual_channel)
			VOP_CTRL_SET(vop2, edp_dual_en, 0);
	}

	if (vp->output_if & VOP_OUTPUT_IF_HDMI0) {
		VOP_GRF_SET(vop2, grf, grf_hdmi0_dsc_en, 0);
		VOP_GRF_SET(vop2, grf, grf_hdmi0_en, 0);
		VOP_CTRL_SET(vop2, hdmi0_data1_sel, 0);
	}

	if (vp->output_if & VOP_OUTPUT_IF_HDMI1) {
		VOP_GRF_SET(vop2, grf, grf_hdmi1_dsc_en, 0);
		VOP_GRF_SET(vop2, grf, grf_hdmi1_en, 0);
		if (dual_channel)
			VOP_CTRL_SET(vop2, hdmi_dual_en, 0);
	}

	if (output_if_is_dpi(vp->output_if)) {
		VOP_CTRL_SET(vop2, rgb_en, 0);
		if (vp->output_if & VOP_OUTPUT_IF_BT656)
			VOP_CTRL_SET(vop2, bt656_en, 0);
		if (vp->output_if & VOP_OUTPUT_IF_BT1120)
			VOP_CTRL_SET(vop2, bt1120_en, 0);
	}

	if (vcstate->output_if & VOP_OUTPUT_IF_DP0)
		VOP_CTRL_SET(vop2, dp0_data1_sel, 0);

	if ((vcstate->output_if & VOP_OUTPUT_IF_DP1) && dual_channel)
		VOP_CTRL_SET(vop2, dp_dual_en, 0);

	if (vcstate->output_if & VOP_OUTPUT_IF_MIPI0)
		VOP_CTRL_SET(vop2, mipi0_data1_sel, 0);

	if ((vcstate->output_if & VOP_OUTPUT_IF_MIPI1) && dual_channel)
		VOP_CTRL_SET(vop2, mipi_dual_en, 0);

	VOP_MODULE_SET(vop2, vp, dual_channel_en, 0);
	VOP_MODULE_SET(vop2, vp, dual_channel_swap, 0);

	/* Make sure reg config take effect before enter standby. */
	vop2_cfg_done(crtc);
	vop2_wait_for_fs_by_done_bit_status(vp);

	vp->output_if = 0;

	vop2_clk_set_parent_extend(vp, vcstate, false);
	/*
	 * Vop standby will take effect at end of current frame,
	 * if dsp hold valid irq happen, it means standby complete.
	 *
	 * we must wait standby complete when we want to disable aclk,
	 * if not, memory bus maybe dead.
	 */
	reinit_completion(&vp->dsp_hold_completion);
	vop2_dsp_hold_valid_irq_enable(crtc);

	spin_lock(&vop2->reg_lock);

	VOP_MODULE_SET(vop2, vp, splice_en, 0);

	VOP_MODULE_SET(vop2, vp, standby, 1);

	spin_unlock(&vop2->reg_lock);

	ret = wait_for_completion_timeout(&vp->dsp_hold_completion, msecs_to_jiffies(100));
	if (!ret)
		DRM_DEV_INFO(vop2->dev, "wait for vp%d dsp_hold timeout\n", vp->id);

	vop2_dsp_hold_valid_irq_disable(crtc);

	vop2_dovi_post_disable(crtc);
	vop2_crtc_disable_irqs(crtc);
	vop2_disable(crtc);

	vop2->active_vp_mask &= ~BIT(vp->id);
	if (vcstate->splice_mode)
		vop2->active_vp_mask &= ~BIT(splice_vp->id);
	vop2->active_display_mask &= ~BIT(vp->id);
	vcstate->splice_mode = false;
	vcstate->output_flags = 0;
	vcstate->output_type = 0;
	vcstate->hdmi_vrr.m_const = 0;
	vcstate->hdmi_vrr.next_tfr_val = 0;
	spin_lock_irq(&vop2->irq_lock);
	vcstate->hdmi_vrr.refresh_rate_ready_to_change = false;
	vcstate->hdmi_vrr.emp_frame_gap = 0;
	vcstate->hdmi_vrr.vrr_type = HDMI_VRR_OFF;
	spin_unlock_irq(&vop2->irq_lock);
	vp->splice_mode_right = false;
	vp->loader_protect = false;
	vp->enabled_win_mask = 0;
	splice_vp->splice_mode_right = false;
	memset(&vp->active_tv_state, 0, sizeof(vp->active_tv_state));
	vop2_unlock(vop2);

	vop2_set_system_status(vop2, false);
	if (!vop2->active_vp_mask)
		rockchip_request_early_suspend();

out:
	if (crtc->state->event && !crtc->state->active) {
		spin_lock_irq(&crtc->dev->event_lock);
		drm_crtc_send_vblank_event(crtc, crtc->state->event);
		spin_unlock_irq(&crtc->dev->event_lock);

		crtc->state->event = NULL;
	}
}

static int vop2_cluster_two_win_mode_check(struct drm_plane_state *pstate)
{
	struct drm_atomic_state *state = pstate->state;
	struct drm_plane *plane = pstate->plane;
	struct vop2_win *win = to_vop2_win(plane);
	struct vop2 *vop2 = win->vop2;
	struct vop2_win *main_win = vop2_find_win_by_phys_id(vop2, win->phys_id);
	struct drm_plane_state *main_pstate;
	int actual_w = drm_rect_width(&pstate->src) >> 16;
	struct drm_framebuffer *fb = pstate->fb;
	u8 block_w = IS_ROCKCHIP_RFBC_MOD(fb->modifier) ? 64 : fb->modifier & AFBC_FORMAT_MOD_BLOCK_SIZE_32x8 ? 32 : 16;
	int xoffset;

	if (pstate->fb->modifier == DRM_FORMAT_MOD_LINEAR)
		xoffset = 0;
	else
		xoffset = pstate->src.x1 >> 16;

	if ((actual_w + xoffset % 16) > 2048) {
		DRM_ERROR("%s act_w(%d) + xoffset(%d) / 16  << 2048 in two win mode\n",
				  win->name, actual_w, xoffset);
		return -EINVAL;
	}

	main_pstate = drm_atomic_get_new_plane_state(state, &main_win->base);

	if (!main_pstate || !main_pstate->fb) {
		DRM_INFO("force to disable %s when cluster-win0 is disabled\n", win->name);
		pstate->visible = false;

		return 0;
	}

	if (pstate->fb->modifier != main_pstate->fb->modifier) {
		DRM_ERROR("%s(fb->modifier: 0x%llx) must use same data layout as %s(fb->modifier: 0x%llx)\n",
				win->name, pstate->fb->modifier, main_win->name, main_pstate->fb->modifier);
		return -EINVAL;
	}

	if (vop2->version >= VOP_VERSION_RK3572) {
		if (rockchip_afbc(plane, fb->modifier) && fb->format->is_yuv) {
			DRM_ERROR("Can't support yuv format with afbc in two win mode\n");
			return -EINVAL;
		}
	}

	if (main_pstate->fb->modifier == DRM_FORMAT_MOD_LINEAR)
		xoffset = 0;
	else
		xoffset = main_pstate->src.x1 >> 16;
	actual_w = drm_rect_width(&main_pstate->src) >> 16;

	if ((actual_w + xoffset % block_w) > 2048) {
		DRM_ERROR("%s act_w(%d) + xoffset(%d) %% %d > 2048 in two win mode\n",
				  main_win->name, actual_w, xoffset, block_w);
		return -EINVAL;
	}

	return 0;
}

static int vop2_cluter_splice_scale_check(struct vop2_win *win, struct drm_plane_state *pstate,
					  u16 hdisplay)
{
	struct drm_rect src = drm_plane_state_src(pstate);
	struct drm_rect dst = drm_plane_state_dest(pstate);
	u16 half_hdisplay = hdisplay >> 1;

	/* scale up is ok */
	if ((drm_rect_width(&src) >> 16) <= drm_rect_width(&dst))
		return 0;

	if ((drm_rect_width(&src) >> 16) <= VOP2_MAX_VP_OUTPUT_WIDTH)
		return 0;
	/*
	 * Cluster scale down limitation in splice mode:
	 * If scale down, must display at horizontal center
	 */
	if ((dst.x1 < half_hdisplay) && (dst.x2 > half_hdisplay)) {
		if ((dst.x2 + dst.x1) != hdisplay) {
			DRM_ERROR("%s src_w: %d dst_w %d dst(%d %d) must scale down at center in splice mode\n",
				  win->name, drm_rect_width(&src) >> 16,
				  drm_rect_width(&dst), dst.x1, dst.x2);
			return -EINVAL;
		}

		if (drm_rect_calc_hscale(&src, &dst, 1, FRAC_16_16(6, 5)) < 0) {
			DRM_ERROR("%s %d --> %d scale down factor should < 1.2 in splice mode\n",
				  win->name, drm_rect_width(&src) >> 16, drm_rect_width(&dst));
			return -EINVAL;
		}
	}

	return 0;
}

static int vop2_plane_splice_check(struct drm_plane *plane, struct drm_plane_state *pstate,
				   struct drm_display_mode *mode)
{
	struct vop2_win *win = to_vop2_win(plane);
	int ret = 0;

	if (!(win->feature & WIN_FEATURE_SPLICE_LEFT)) {
		DRM_ERROR("%s can't be left win in splice mode\n", win->name);
		return -EINVAL;
	}

	if (win->feature & WIN_FEATURE_CLUSTER_SUB) {
		DRM_ERROR("%s can't use two win mode in splice mode\n", win->name);
		return -EINVAL;
	}

	if ((pstate->rotation & DRM_MODE_ROTATE_270) ||
	    (pstate->rotation & DRM_MODE_ROTATE_90) ||
	    (pstate->rotation & DRM_MODE_REFLECT_X)) {
		DRM_ERROR("%s can't rotate 270/90 and xmirror in splice mode\n", win->name);
		return -EINVAL;
	}

	/* check for cluster splice scale down */
	if (win->feature & WIN_FEATURE_CLUSTER_MAIN)
		ret = vop2_cluter_splice_scale_check(win, pstate, mode->hdisplay);

	return ret;
}

/*
 * 1. NV12/NV16/YUYV xoffset must aligned as 2 pixel;
 * 2. NV12/NV15 yoffset must aligned as 2 pixel;
 * 3. NV30 xoffset must aligned as 4 pixel;
 * 4. NV15/NV20 xoffset must aligend as 8 pixel at rk3568/rk3588/rk3528/rk3562,
 *    others must aligned as 4 pixel;
 */
static int vop2_linear_yuv_format_check(struct drm_plane *plane, struct drm_plane_state *state)
{
	struct vop2_plane_state *vpstate = to_vop2_plane_state(state);
	struct drm_crtc *crtc = state->crtc;
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2_win *win = to_vop2_win(plane);
	struct drm_framebuffer *fb = state->fb;
	struct drm_rect *src = &vpstate->src;
	u32 val = 0, src_h = 0;

	if (vpstate->afbc_en || vpstate->tiled_en || !fb->format->is_yuv)
		return 0;

	switch (fb->format->format) {
	case DRM_FORMAT_NV12:
	case DRM_FORMAT_NV21:
		val = src->x1 >> 16;
		if (val % 2) {
			src->x1 = ALIGN(val, 2) << 16;
			DRM_WARN("VP%d %s src x offset[%d] must aligned as 2 pixel at NV12 fmt, and adjust to: %d\n", vp->id, win->name, val, src->x1 >> 16);
		}
		val = src->y1 >> 16;
		if (val % 2) {
			src->y1 = ALIGN(val, 2) << 16;
			DRM_WARN("VP%d %s src y offset[%d] must aligned as 2 pixel at NV12 fmt, and adjust to: %d\n", vp->id, win->name, val, src->y1 >> 16);
		}
		if (vp->vop2->version == VOP_VERSION_RK3528 ||
		    vp->vop2->version == VOP_VERSION_RK3562 ||
		    vp->vop2->version == VOP_VERSION_RK3576) {
			src_h = drm_rect_height(src) >> 16;
			if (src_h % 2) {
				src->y2 = src->y1 + (ALIGN_DOWN(src_h, 2) << 16);
				DRM_WARN("VP%d %s src_h[%d] must aligned as 2 line at NV12/NV21 fmt, and adjust to: %d\n", vp->id, win->name, src_h, drm_rect_height(src) >> 16);
			}
		}

		break;
	case DRM_FORMAT_NV15:
		val = src->y1 >> 16;
		if (val % 2) {
			src->y1 = ALIGN(val, 2) << 16;
			DRM_WARN("VP%d %s src y offset[%d] must aligned as 2 pixel at NV15 fmt, and adjust to: %d\n", vp->id, win->name, val, src->y1 >> 16);
		}
		if (vp->vop2->version == VOP_VERSION_RK3568 ||
		    vp->vop2->version == VOP_VERSION_RK3588 ||
		    vp->vop2->version == VOP_VERSION_RK3528 ||
		    vp->vop2->version == VOP_VERSION_RK3562) {
			val = src->x1 >> 16;
			if (val % 8) {
				src->x1 = ALIGN(val, 8) << 16;
				DRM_WARN("VP%d %s src x offset[%d] must aligned as 8 pixel at NV15 fmt, and adjust to: %d\n", vp->id, win->name, val, src->x1 >> 16);
			}
		} else {
			val = src->x1 >> 16;
			if (val % 4) {
				src->x1 = ALIGN(val, 4) << 16;
				DRM_WARN("VP%d %s src x offset[%d] must aligned as 4 pixel at NV15 fmt, and adjust to: %d\n", vp->id, win->name, val, src->x1 >> 16);
			}
		}
		if (vp->vop2->version == VOP_VERSION_RK3528 ||
		    vp->vop2->version == VOP_VERSION_RK3562 ||
		    vp->vop2->version == VOP_VERSION_RK3576) {
			src_h = drm_rect_height(src) >> 16;
			if (src_h % 2) {
				src->y2 = src->y1 + (ALIGN_DOWN(src_h, 2) << 16);
				DRM_WARN("VP%d %s src_h[%d] must aligned as 2 line at NV15/NV51 fmt, and adjust to: %d\n", vp->id, win->name, src_h, drm_rect_height(src) >> 16);
			}
		}

		break;
	case DRM_FORMAT_NV16:
	case DRM_FORMAT_NV61:
	case DRM_FORMAT_YUYV:
	case DRM_FORMAT_YVYU:
	case DRM_FORMAT_VYUY:
	case DRM_FORMAT_UYVY:
		val = src->x1 >> 16;
		if (val % 2) {
			src->x1 = ALIGN(val, 2) << 16;
			DRM_WARN("VP%d %s src x offset[%d] must aligned as 2 pixel at YUYV fmt, and adjust to: %d\n", vp->id, win->name, val, src->x1 >> 16);
		}
		break;
	case DRM_FORMAT_NV20:
		if (vp->vop2->version == VOP_VERSION_RK3568 ||
		    vp->vop2->version == VOP_VERSION_RK3588 ||
		    vp->vop2->version == VOP_VERSION_RK3528 ||
		    vp->vop2->version == VOP_VERSION_RK3562) {
			val = src->x1 >> 16;
			if (val % 8) {
				src->x1 = ALIGN(val, 8) << 16;
				DRM_WARN("VP%d %s src x offset[%d] must aligned as 8 pixel at NV20 fmt, and adjust to: %d\n", vp->id, win->name, val, src->x1 >> 16);
			}
		} else {
			val = src->x1 >> 16;
			if (val % 4) {
				src->x1 = ALIGN(val, 4) << 16;
				DRM_WARN("VP%d %s src x offset[%d] must aligned as 4 pixel at NV20 fmt, and adjust to: %d\n", vp->id, win->name, val, src->x1 >> 16);
			}
		}
		break;
	case DRM_FORMAT_NV30:
		val = src->x1 >> 16;
		if (val % 4) {
			src->x1 = ALIGN(val, 4) << 16;
			DRM_WARN("VP%d %s src x offset[%d] must aligned as 4 pixel at NV30 fmt, and adjust to: %d\n", vp->id, win->name, val, src->x1 >> 16);
		}
		break;
	default:
		return 0;
	}

	return 0;
}

static int
vop2_plane_pixel_shift_adjust(struct drm_crtc *crtc, struct drm_plane_state *pstate,
			      struct rockchip_crtc_state *vcstate, struct vop2_win *win)
{
	struct vop2_plane_state *vpstate = to_vop2_plane_state(pstate);
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct drm_display_mode *mode = &crtc->state->adjusted_mode;
	struct drm_rect *src = &vpstate->src;
	uint32_t x1, x2, y1, y2, check_size, actual_w;

	x1 = pstate->dst.x1 + vcstate->shift_x;
	x2 = pstate->dst.x2 + vcstate->shift_x;
	y1 = pstate->dst.y1 + vcstate->shift_y;
	y2 = pstate->dst.y2 + vcstate->shift_y;

	/* If all content of plane is invisible, then ignore to adjust this plane */
	if (x1 > mode->crtc_hdisplay)
		return 0;

	if (x2 > mode->crtc_hdisplay)
		x2 = mode->crtc_hdisplay;

	check_size = mode->flags & DRM_MODE_FLAG_INTERLACE ? mode->vdisplay : mode->crtc_vdisplay;
	if (y1 > check_size)
		return 0;

	if (y2 > check_size)
		y2 = check_size;

	if (vop2->version == VOP_VERSION_RK3568) {
		if (!vop2_cluster_window(win)) {
			actual_w = drm_rect_width(src) >> 16;
			/* workaround for MODE 16 == 1 at scale down mode */
			if ((actual_w & 0xf) == 1)
				pstate->src.x2 -= 1 << 16;

			/* workaround for MODE 2 == 1 at scale down mode */
			if ((x2 - x1) & 0x1)
				x2 -= 1;
		}
	}

	pstate->dst.x1 = x1;
	pstate->dst.x2 = x2;
	pstate->dst.y1 = y1;
	pstate->dst.y2 = y2;

	return 0;
}

static int compare_msmart_grid_scan_point(const void *a, const void *b)
{

	const struct msmart_grid_scan_point *scan_pa = (const struct msmart_grid_scan_point *)a;
	const struct msmart_grid_scan_point *scan_pb = (const struct msmart_grid_scan_point *)b;

	if (scan_pa->point_y != scan_pb->point_y)
		return scan_pa->point_y - scan_pb->point_y;

	return scan_pa->delta - scan_pb->delta;
}

/*
 * Algorithm: Count of rectangles hit by a scan-line
 * 1.Scan Point Generation
 *   For every grid rectangle (x, y, w, h) create two scan points:
 *   Start-point: (y, +1). (rectangle becomes active at y)
 *   End-point: (y + h, –1). (rectangle ceases to be active at y + h)
 * 2.Sorting
 *   Sort all scan points by increasing y.
 *   If two scan points share the same y, process the –1 point before the +1
 *   point(“exit before enter”).
 * 3.Linear Sweep
 *   Initialize current_count = 0, then sweep every scan point:
 *   current_count ← current_count + Δ (+1 or –1)
 * 4.Check Result
 *   if current_count > max_grid_per_row, then the grid layout is illegal.
 */
static int vop3_msmart_grid_max_grid_per_row_check(struct drm_plane *plane,
						    struct drm_atomic_state *state,
						    struct msmart_data *msmart_data,
						    int max_grid_per_row)
{
	struct msmart_grid_scan_point *scan_points;
	int i, scan_point_count = 0;
	int current_count = 0;
	int current_py = 0;

	scan_points = kmalloc_array(msmart_data->active_grid_num * 2,
				    sizeof(struct msmart_grid_scan_point),
				    GFP_KERNEL);
	if (!scan_points)
		return -ENOMEM;

	/* generate scan points */
	for (i = 0; i < msmart_data->active_grid_num; i++) {
		scan_points[scan_point_count].point_y = msmart_data->grid[i].dst_y;
		scan_points[scan_point_count].delta = 1;
		scan_point_count++;

		scan_points[scan_point_count].point_y = msmart_data->grid[i].dst_y +
							msmart_data->grid[i].dst_h;
		scan_points[scan_point_count].delta = -1;
		scan_point_count++;
	}

	sort(scan_points, scan_point_count, sizeof(struct msmart_grid_scan_point),
	     compare_msmart_grid_scan_point, NULL);

	for (i = 0; i < scan_point_count; i++) {
		current_count += scan_points[i].delta;
		if (current_count < 0)
			current_count = 0;
		current_py = scan_points[i].point_y;
		if (current_count > max_grid_per_row) {
			drm_err(plane->dev, "the grid exceed %d in row:%d\n", max_grid_per_row,
				current_py);
			kfree(scan_points);
			return -EINVAL;
		}
	}

	kfree(scan_points);

	return 0;
}

static bool vop3_msmart_grid_overlap_check(struct drm_plane *plane,
					    struct msmart_data *msmart_data)
{
	struct drm_rect dst0, dst1;
	int i, j;

	for (i = 0; i < msmart_data->active_grid_num - 1; i++) {
		dst0.x1 = msmart_data->grid[i].dst_x;
		dst0.y1 = msmart_data->grid[i].dst_y;
		dst0.x2 = msmart_data->grid[i].dst_x + msmart_data->grid[i].dst_w;
		dst0.y2 = msmart_data->grid[i].dst_y + msmart_data->grid[i].dst_h;

		for (j = i + 1; j < msmart_data->active_grid_num; j++) {
			dst1.x1 = msmart_data->grid[j].dst_x;
			dst1.y1 = msmart_data->grid[j].dst_y;
			dst1.x2 = msmart_data->grid[j].dst_x + msmart_data->grid[j].dst_w;
			dst1.y2 = msmart_data->grid[j].dst_y + msmart_data->grid[j].dst_h;

			if (drm_rect_intersect(&dst1, &dst0)) {
				drm_err(plane->dev, "grid%d and grid%d overlap\n", i, j);
				return true;
			}
		}
	}

	return false;
}

/*
 * 1. NV12, NV21, NV16, NV61 act_width must aligned as 2 pixels;
 * 2. NV12, NV21, NV16, NV61 act_xoffset must aligned as 2 pixels;
 * 3. NV15, NV20, NV30 act_width must aligned as 2 pixels;
 * 4. NV30, NV20, NV15 act_xoffset must aligned as 4 pixels;
 * 5. NV12, NV21, NV15 act_height must aligned as 2 lines;
 * 6. NV12, NV21, NV15 act_yoffset must aligned as 2 lines;
 */
static int vop3_msmart_grid_linear_yuv_format_check(struct drm_plane *plane,
						    struct rockchip_vop_msmart_grid *grid,
						    struct drm_framebuffer *fb)
{
	u32 val = 0;

	if (!fb->format->is_yuv)
		return 0;

	switch (fb->format->format) {
	case DRM_FORMAT_NV12:
	case DRM_FORMAT_NV21:
		val = grid->src_w >> 16;
		if (val % 2)
			drm_warn(plane->dev, "%p4cc fmt src w:%d not 2 pixel align\n",
				 &fb->format->format, val);

		val = grid->src_h >> 16;
		if (val % 2) {
			grid->src_h = ALIGN(val, 2) << 16;
			grid->dst_h = ALIGN(val, 2);
			drm_warn(plane->dev, "%p4cc fmt src h:%d need 2 line align\n",
				 &fb->format->format, val);
		}
		val = grid->src_x >> 16;
		if (val % 2) {
			grid->src_x = ALIGN(val, 2) << 16;
			drm_warn(plane->dev, "%p4cc fmt src x:%d need 2 pixel align\n",
				 &fb->format->format, val);
		}
		val = grid->src_y >> 16;
		if (val % 2) {
			grid->src_y = ALIGN(val, 2) << 16;
			drm_warn(plane->dev, "%p4cc fmt src y:%d need 2 line align\n",
				 &fb->format->format, val);
		}
		break;
	case DRM_FORMAT_NV15:
		val = grid->src_w >> 16;
		if (val % 2)
			drm_warn(plane->dev, "NV15 fmt src w:%d not 2 pixel align\n", val);

		val = grid->src_h >> 16;
		if (val % 2) {
			grid->src_h = ALIGN(val, 2) << 16;
			grid->dst_h = ALIGN(val, 2);
			drm_warn(plane->dev, "NV15 fmt src h:%d need 2 line align\n", val);
		}
		val = grid->src_x >> 16;
		if (val % 4) {
			grid->src_x = ALIGN(val, 4) << 16;
			drm_warn(plane->dev, "NV15 fmt src x:%d need 4 pixel align\n", val);
		}
		val = grid->src_y >> 16;
		if (val % 2) {
			grid->src_y = ALIGN(val, 2) << 16;
			drm_warn(plane->dev, "NV15 fmt src y:%d need 2 line align\n", val);
		}
		break;
	case DRM_FORMAT_NV16:
	case DRM_FORMAT_NV61:
		val = grid->src_w >> 16;
		if (val % 2)
			drm_warn(plane->dev, "%p4cc fmt src w:%d not 2 pixel align\n",
				 &fb->format->format, val);

		val = grid->src_x >> 16;
		if (val % 2) {
			grid->src_x = ALIGN(val, 2) << 16;
			drm_warn(plane->dev, "%p4cc fmt src x:%d need 2 pixel align\n",
				 &fb->format->format, val);
		}
		break;
	case DRM_FORMAT_NV20:
	case DRM_FORMAT_NV30:
		val = grid->src_w >> 16;
		if (val % 2)
			drm_warn(plane->dev, "%p4cc fmt src w:%d not 2 pixel align\n",
				 &fb->format->format, val);

		val = grid->src_x >> 16;
		if (val % 4) {
			grid->src_x = ALIGN(val, 4) << 16;
			drm_warn(plane->dev, "%p4cc fmt src x:%d need 4 pixel align\n",
				 &fb->format->format, val);
		}
		break;
	default:
		return 0;
	}

	return 0;
}

/*
 * For RK3572 MSMART0/1, the min actual width limit as follow:
 * NV12/NV21, NV16/NV61, NV24/NV42: actual_w >= 17
 * Others: actual_w >= 16
 */
static int vop3_msmart_min_width_check(struct drm_plane *plane, uint32_t format, uint32_t actual_w)
{
	switch (format) {
	case DRM_FORMAT_NV12:
	case DRM_FORMAT_NV21:
	case DRM_FORMAT_NV16:
	case DRM_FORMAT_NV61:
	case DRM_FORMAT_NV24:
	case DRM_FORMAT_NV42:
		if (actual_w <= 16) {
			drm_err(plane->dev, "%s %p4cc actual width %d <= 16\n", plane->name,
				&format, actual_w);
			return -EINVAL;
		}
		break;
	default:
		if (actual_w <= 15) {
			drm_err(plane->dev, "%s %p4cc actual width %d <= 15\n", plane->name,
				&format, actual_w);
			return -EINVAL;
		}
		break;
	};

	return 0;
}

static int vop3_msmart_grid_check(struct drm_plane *plane, struct drm_atomic_state *state)
{
	struct drm_plane_state *pstate = drm_atomic_get_new_plane_state(state, plane);
	struct drm_rect src;
	struct drm_rect dst;
	struct drm_crtc *crtc = pstate->crtc;
	struct drm_crtc_state *cstate;
	struct vop2_plane_state *vpstate = to_vop2_plane_state(pstate);
	struct vop2_win *win = to_vop2_win(plane);
	struct vop2 *vop2 = win->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_win_data *win_data = &vop2_data->win[win->win_id];
	struct rockchip_vop_msmart_grid *grid;
	struct msmart_data *msmart_data;
	struct drm_framebuffer *fb;
	int min_scale = win->regs->scl ? FRAC_16_16(1, 8) : DRM_PLANE_NO_SCALING;
	int max_scale = win->regs->scl ? FRAC_16_16(2, 1) - 1 : DRM_PLANE_NO_SCALING;
	int hdisplay, vdisplay;
	int hscale, vscale;
	int i;

	cstate = drm_atomic_get_existing_crtc_state(pstate->state, crtc);

	msmart_data = (struct msmart_data *)vpstate->msmart_data->data;
	if (msmart_data->active_grid_num  > win->max_grids) {
		drm_err(plane->dev, "config too much msmart grids: %d, the max grids are %d\n",
			msmart_data->active_grid_num, win->max_grids);
		return -EINVAL;
	}

	if (msmart_data->active_grid_num < win->min_grids) {
		drm_err(plane->dev, "config too few msmart grids: %d, the min grids are %d\n",
			msmart_data->active_grid_num, win->min_grids);
		return -EINVAL;
	}

	rockchip_drm_dbg(vop2->dev, VOP_DEBUG_PLANE,
			 "grid total src: %d x %d, crtc: %d, %d, %d, %d\n", msmart_data->src_w,
			 msmart_data->src_h, msmart_data->crtc_x, msmart_data->crtc_y,
			 msmart_data->crtc_w, msmart_data->crtc_h);
	for (i = 0; i < msmart_data->active_grid_num; i++) {
		rockchip_drm_dbg(vop2->dev, VOP_DEBUG_PLANE,
				 "grid%d: fb: %d, dst: %d %d %d %d, src:%d %d %d %d\n", i,
				 msmart_data->grid[i].fb_id,
				 msmart_data->grid[i].dst_x, msmart_data->grid[i].dst_y,
				 msmart_data->grid[i].dst_w, msmart_data->grid[i].dst_h,
				 msmart_data->grid[i].src_x >> 16,
				 msmart_data->grid[i].src_y >> 16,
				 msmart_data->grid[i].src_w >> 16,
				 msmart_data->grid[i].src_h >> 16);
	}

	if ((pstate->rotation & (DRM_MODE_REFLECT_X | DRM_MODE_ROTATE_90 |
				 DRM_MODE_ROTATE_270))) {
		drm_err(plane->dev, "msmart laye don't support  y mirror or rotation\n");
		return -EINVAL;
	}

	if ((msmart_data->src_w >> 16) > win_data->max_input.width ||
	    (msmart_data->src_h >> 16) > win_data->max_input.height) {
		drm_err(plane->dev, "src size %dx%d exceed the limit %dx%d\n",
			msmart_data->src_w >> 16, msmart_data->src_h >> 16,
			win_data->max_input.width,  win_data->max_input.height);
		return -EINVAL;
	}

	if (msmart_data->crtc_w > win_data->max_output.width ||
	    msmart_data->crtc_h > win_data->max_output.height) {
		drm_err(plane->dev, "dst size %dx%d exceed the limit %dx%d\n",
			msmart_data->crtc_w, msmart_data->crtc_h,
			win_data->max_output.width,  win_data->max_output.height);
		return -EINVAL;
	}

	drm_mode_get_hv_timing(&cstate->mode, &hdisplay, &vdisplay);
	if (msmart_data->crtc_x + msmart_data->crtc_w > hdisplay ||
	    msmart_data->crtc_y + msmart_data->crtc_h > vdisplay) {
		drm_err(plane->dev, "illegal crtc parameters: %d, %d, %d, %d\n",
			msmart_data->crtc_x, msmart_data->crtc_y, msmart_data->crtc_w,
			msmart_data->crtc_h);
		return -EINVAL;
	}

	src.x1 = 0;
	src.x2 = msmart_data->src_w;
	src.y1 = 0;
	src.y2 = msmart_data->src_h;
	dst.x1 = msmart_data->crtc_x;
	dst.x2 = msmart_data->crtc_x + msmart_data->crtc_w;
	dst.y1 = msmart_data->crtc_y;
	dst.y2 = msmart_data->crtc_y + msmart_data->crtc_h;
	hscale = drm_rect_calc_hscale(&src, &dst, min_scale, max_scale);
	vscale = drm_rect_calc_vscale(&src, &dst, min_scale, max_scale);
	if (hscale < 0 || vscale < 0) {
		drm_err(plane->dev, "Invalid scaling of msmart\n");
		return -EINVAL;
	}

	for (i = 0; i < msmart_data->active_grid_num; i++) {
		grid = &msmart_data->grid[i];
		fb = drm_framebuffer_lookup(plane->dev, NULL, grid->fb_id);
		if (!fb) {
			drm_err(plane->dev, "Unknown sub plane%d framebuffer id :0x%x\n", i,
				grid->fb_id);
			return -ENOENT;
		}

		if (vpstate->format != vop2_convert_format(fb->format->format)) {
			drm_err(plane->dev, "framebuffer:%d format:%d mismatch target format:%d\n",
				grid->fb_id, vpstate->format,
				vop2_convert_format(fb->format->format));
			drm_framebuffer_put(fb);
			return -EINVAL;
		}

		if (vop3_msmart_grid_linear_yuv_format_check(plane, grid, fb)) {
			drm_framebuffer_put(fb);
			return -EINVAL;
		}

		if (vop3_msmart_min_width_check(plane, fb->format->format,
						grid->src_w >> 16)) {
			drm_framebuffer_put(fb);
			return -EINVAL;
		}

		/* msmart grid src should not exceed the framebuffer */
		if ((grid->src_x >> 16) + (grid->src_w >> 16) > fb->width) {
			drm_err(plane->dev,
				"sub plane%d src_x:%d + src_w:%d exceed fb width:%d\n",
				i, grid->src_x >> 16, grid->src_w >> 16, fb->width);
			drm_framebuffer_put(fb);
			return -EINVAL;
		}
		if ((grid->src_y >> 16) + (grid->src_h >> 16) > fb->height) {
			drm_err(plane->dev,
				"sub plane%d src_y:%d + src_h:%d exceed fb height:%d\n",
				i, grid->src_y >> 16, grid->src_h >> 16, fb->height);
			drm_framebuffer_put(fb);
			return -EINVAL;
		}

		/* msmart grid min size is 4x4 */
		if ((grid->src_w >> 16) < 4 || (grid->src_h >> 16) < 4 ||
		    grid->dst_w < 4 || grid->dst_h < 4) {
			drm_err(plane->dev,
				"sub plane%d invalid size:%dx%d->%dx%d, min size is 4x4\n",
				i, grid->src_w >> 16, grid->src_h >> 16,
				grid->dst_w, grid->dst_h);
			drm_framebuffer_put(fb);
			return -EINVAL;
		}

		/* msmart sub grid need src rect equal to dst rect */
		if ((grid->src_w >> 16) != grid->dst_w ||
		    (grid->src_h >> 16) != grid->dst_h) {
			drm_err(plane->dev,
				"sub plane%d invalid size:%dx%d->%dx%d, src should equal to crtc",
				i, grid->src_w >> 16, grid->src_h >> 16,
				grid->dst_w, grid->dst_h);
			drm_framebuffer_put(fb);
			return -EINVAL;
		}

		/* msmart grid don't exceed the msmart layer size */
		if (grid->dst_x + grid->dst_w > (msmart_data->src_w >> 16) ||
		    grid->dst_y + grid->dst_h > (msmart_data->src_h >> 16)) {
			drm_err(plane->dev,
				"sub plane%d invalid dst size:%d, %d, %d, %d, exceed the max size",
				i, grid->dst_x, grid->dst_y, grid->dst_w,
				grid->dst_h);
			drm_framebuffer_put(fb);
			return -EINVAL;
		}

		drm_framebuffer_put(fb);
	}

	/* msmart grid overlap check */
	if (vop3_msmart_grid_overlap_check(plane, msmart_data))
		return -EINVAL;

	/* check the max grid number in a row */
	if (vop3_msmart_grid_max_grid_per_row_check(plane, state, msmart_data,
						    win->max_grids_per_row))
		return -EINVAL;

	return 0;
}

static int vop2_plane_atomic_check(struct drm_plane *plane, struct drm_atomic_state *state)
{
	struct drm_plane_state *pstate = drm_atomic_get_new_plane_state(state, plane);
	struct vop2_plane_state *vpstate = to_vop2_plane_state(pstate);
	struct vop2_win *win = to_vop2_win(plane);
	struct vop2_win *splice_win;
	struct vop2 *vop2 = win->vop2;
	struct drm_framebuffer *fb = pstate->fb;
	struct drm_display_mode *mode;
	struct drm_crtc *crtc = pstate->crtc;
	struct drm_crtc_state *cstate;
	struct rockchip_crtc_state *vcstate;
	struct vop2_video_port *vp;
	struct drm_rect *dest = &vpstate->dest;
	struct drm_rect *src = &vpstate->src;
	struct drm_gem_object *obj, *uv_obj;
	struct rockchip_gem_object *rk_obj, *rk_uv_obj;
	int min_scale = win->regs->scl ? FRAC_16_16(1, 8) : DRM_PLANE_NO_SCALING;
	int max_scale = win->regs->scl ? FRAC_16_16(8, 1) : DRM_PLANE_NO_SCALING;
	uint32_t tile_size = 1;
	int max_input_w;
	int max_input_h;
	unsigned long offset;
	dma_addr_t dma_addr;
	int ret;

	crtc = crtc ? crtc : plane->state->crtc;
	if (!crtc || !fb) {
		plane->state->visible = false;
		return 0;
	}

	vp = to_vop2_video_port(crtc);

	cstate = drm_atomic_get_existing_crtc_state(pstate->state, crtc);
	if (WARN_ON(!cstate))
		return -EINVAL;

	mode = &cstate->mode;
	vcstate = to_rockchip_crtc_state(cstate);

	/* Need consider the processing result of esmart_lb_mode in vop2_get_max_output_width() */
	max_input_w = win->input_width_prop->values[1];
	max_input_h = win->input_height_prop->values[1];

	if (vop2_has_feature(win->vop2, VOP_FEATURE_SPLICE)) {
		if (mode->hdisplay > VOP2_MAX_VP_OUTPUT_WIDTH) {
			vcstate->splice_mode = true;
			ret = vop2_plane_splice_check(plane, pstate, mode);
			if (ret < 0)
				return ret;
			splice_win = vop2_find_win_by_phys_id(vop2, win->splice_win_id);
			splice_win->splice_mode_right = true;
			splice_win->left_win = win;
			win->splice_win = splice_win;
			max_input_w <<= 1;
		}
	}

	vpstate->xmirror_en = (pstate->rotation & DRM_MODE_REFLECT_X) ? 1 : 0;
	vpstate->ymirror_en = (pstate->rotation & DRM_MODE_REFLECT_Y) ? 1 : 0;
	vpstate->rotate_270_en = (pstate->rotation & DRM_MODE_ROTATE_270) ? 1 : 0;
	vpstate->rotate_90_en = (pstate->rotation & DRM_MODE_ROTATE_90) ? 1 : 0;

	if (vpstate->rotate_270_en && vpstate->rotate_90_en) {
		DRM_ERROR("Can't rotate 90 and 270 at the same time\n");
		return -EINVAL;
	}

	ret = drm_atomic_helper_check_plane_state(pstate, cstate,
						  min_scale, max_scale,
						  true, true);
	if (ret)
		return ret;

	if (!pstate->visible) {
		DRM_ERROR("%s is invisible(src: pos[%d, %d] rect[%d x %d] dst: pos[%d, %d] rect[%d x %d]\n",
			  plane->name, pstate->src_x >> 16, pstate->src_y >> 16, pstate->src_w >> 16,
			  pstate->src_h >> 16, pstate->crtc_x, pstate->crtc_y, pstate->crtc_w,
			  pstate->crtc_h);
		return 0;
	}

	if (vcstate->shift_x || vcstate->shift_y)
		vop2_plane_pixel_shift_adjust(crtc, pstate, vcstate, win);

	src->x1 = pstate->src.x1;
	src->y1 = pstate->src.y1;
	src->x2 = pstate->src.x2;
	src->y2 = pstate->src.y2;
	dest->x1 = pstate->dst.x1;
	dest->y1 = pstate->dst.y1;
	dest->x2 = pstate->dst.x2;
	dest->y2 = pstate->dst.y2;

	vpstate->zpos = pstate->zpos;
	vpstate->global_alpha = pstate->alpha >> 8;
	vpstate->blend_mode = pstate->pixel_blend_mode;
	if (vop2_cluster_window(win))
		vpstate->format = vop2_convert_cluster_format(fb->format->format);
	else
		vpstate->format = vop2_convert_format(fb->format->format);
	if (vpstate->format < 0)
		return vpstate->format;

	if (drm_rect_width(src) >> 16 < 4 || drm_rect_height(src) >> 16 < 4 ||
	    drm_rect_width(dest) < 4 || drm_rect_height(dest) < 4) {
		if (plane->type != DRM_PLANE_TYPE_CURSOR)
			DRM_ERROR("Invalid size: %dx%d->%dx%d, min size is 4x4 at %s\n",
				  drm_rect_width(src) >> 16, drm_rect_height(src) >> 16,
				  drm_rect_width(dest), drm_rect_height(dest),
				  win->name);
		pstate->visible = false;
		return 0;
	}

	if (drm_rect_width(src) >> 16 > max_input_w ||
	    drm_rect_height(src) >> 16 > max_input_h) {
		DRM_ERROR("Invalid source: %dx%d. max input: %dx%d at %s\n",
			  drm_rect_width(src) >> 16,
			  drm_rect_height(src) >> 16,
			  max_input_w,
			  max_input_h,
			  win->name);
		return -EINVAL;
	}

	if (vop2_msmart_window(win)) {
		if (vpstate->msmart_data && vpstate->msmart_data->data) {
			ret = vop3_msmart_min_width_check(plane, fb->format->format,
							  drm_rect_width(src) >> 16);
			if (ret)
				return ret;
		}
	}

	if (rockchip_afbc(plane, fb->modifier) || rockchip_rfbc(plane, fb->modifier))
		vpstate->afbc_en = true;
	else
		vpstate->afbc_en = false;

	vpstate->tiled_en = rockchip_tiled(plane, fb->modifier) ?
				fb->modifier & ROCKCHIP_TILED_BLOCK_SIZE_MASK : 0;
	if (vpstate->tiled_en && vpstate->afbc_en) {
		DRM_ERROR("%s afbc and tiled format can't be enabled at same time(modifier: 0x%llx)\n",
			  win->name, fb->modifier);
		return -EINVAL;
	}
	if (vpstate->tiled_en)
		tile_size = vpstate->tiled_en == ROCKCHIP_TILED_BLOCK_SIZE_8x8 ? 8 : 4;

	/*
	 * This is special feature at rk356x, the cluster layer only can support
	 * afbc format and can't support linear format;
	 */
	if (vp->vop2->version == VOP_VERSION_RK3568) {
		if (vop2_cluster_window(win) && !vpstate->afbc_en) {
			DRM_ERROR("Unsupported linear format at %s\n", win->name);
			return -EINVAL;
		}
	}

	if (vp->vop2->version == VOP_VERSION_RK3588) {
		if (!vpstate->afbc_en &&
		    (fb->format->format == DRM_FORMAT_XRGB2101010 ||
		     fb->format->format == DRM_FORMAT_XBGR2101010)) {
			DRM_ERROR("Unsupported linear XRGB2101010 at %s\n", win->name);
			return -EINVAL;
		}

		if (vop2_cluster_window(win) && !vpstate->afbc_en && fb->format->is_yuv) {
			DRM_ERROR("Unsupported linear yuv format at %s\n", win->name);
			return -EINVAL;
		}
	}

	/* Cluster can't support xmirror/rotate90/rotate270 when it isn't fbc format. */
	if (vop2_cluster_window(win) && !vpstate->afbc_en &&
	    (pstate->rotation & (DRM_MODE_REFLECT_X | DRM_MODE_ROTATE_90 | DRM_MODE_ROTATE_270))) {
		DRM_ERROR("Unsupported linear rotation(%d) format at %s\n",
			  pstate->rotation, win->name);
		return -EINVAL;
	}

	/* Cluster can't support xmirror/ymirror/rotate90/rotate270 when it is tiled format. */
	if (vop2_cluster_window(win) && vpstate->tiled_en &&
	    (pstate->rotation & (DRM_MODE_REFLECT_X | DRM_MODE_REFLECT_Y |
				 DRM_MODE_ROTATE_90 | DRM_MODE_ROTATE_270))) {
		DRM_ERROR("Unsupported x/y mirror or rotation(%d) tiled format at %s\n",
			  pstate->rotation, win->name);
		return -EINVAL;
	}

	if (win->feature & WIN_FEATURE_CLUSTER_SUB) {
		ret = vop2_cluster_two_win_mode_check(pstate);
		if (ret < 0)
			return ret;
	}

	vop2_linear_yuv_format_check(plane, pstate);

	if (fb->format->char_per_block[0] == 0)
		offset = ALIGN_DOWN(src->x1 >> 16, tile_size) * fb->format->cpp[0] * tile_size;
	else
		offset = drm_format_info_min_pitch(fb->format, 0, ALIGN_DOWN(src->x1 >> 16, tile_size)) * tile_size;
	vpstate->offset = offset + fb->offsets[0];

	/*
	 * AFBC HDR_PTR must set to the zero offset of the framebuffer.
	 */
	if (vpstate->afbc_en)
		offset = 0;
	else if (vpstate->ymirror_en)
		offset += ((src->y2 >> 16) - 1) * fb->pitches[0];
	else
		offset += ALIGN_DOWN(src->y1 >> 16, tile_size) * fb->pitches[0];

	if (vop2_msmart_window(win)) {
		if (vpstate->msmart_data && vpstate->msmart_data->data) {
			ret = vop3_msmart_grid_check(plane, state);
			if (ret)
				return ret;
		}
	}

	obj = fb->obj[0];
	rk_obj = to_rockchip_obj(obj);

	vpstate->yrgb_mst = rk_obj->dma_addr + offset + fb->offsets[0];
	if (rockchip_drm_format_info_has_uv_plane(fb->format)) {
		int hsub = fb->format->hsub;
		int vsub = fb->format->vsub;

		if (fb->format->char_per_block[0] == 0) {
			offset = ALIGN_DOWN(src->x1 >> 16, tile_size) * fb->format->cpp[1] / hsub * tile_size;
		} else {
			offset = drm_format_info_min_pitch(fb->format, 1, ALIGN_DOWN(src->x1 >> 16, tile_size)) * tile_size;
			offset /= hsub;
		}

		if (vpstate->tiled_en)
			offset /= vsub;
		offset += ALIGN_DOWN(src->y1 >> 16, tile_size) * fb->pitches[1] / vsub;

		uv_obj = fb->obj[1];
		rk_uv_obj = to_rockchip_obj(uv_obj);

		if (vpstate->ymirror_en && !vpstate->afbc_en)
			offset += fb->pitches[1] * ((pstate->src_h >> 16) - vsub) / vsub;
		dma_addr = rk_uv_obj->dma_addr + offset + fb->offsets[1];
		vpstate->uv_mst = dma_addr;
		/* tile 4x4 m0 format, y and uv is packed together */
		if (vpstate->tiled_en == ROCKCHIP_TILED_BLOCK_SIZE_4x4_MODE0)
			vpstate->yrgb_mst += offset;
	}
	vpstate->fb_size = rk_obj->size;

	if (win->feature & WIN_FEATURE_DCI) {
		if (vpstate->dci_data)
			vp->has_dci_enabled_win = true;
		else
			vp->has_dci_enabled_win = false;
	}

	return 0;
}

static void vop2_plane_atomic_disable(struct drm_plane *plane, struct drm_atomic_state *state)
{
	struct drm_plane_state *old_pstate = NULL;
	struct vop2_win *win = to_vop2_win(plane);
	struct vop2 *vop2 = win->vop2;
	struct drm_plane_state *pstate;
	struct drm_crtc *crtc;
	struct vop2_video_port *vp;

	rockchip_drm_dbg(vop2->dev, VOP_DEBUG_PLANE, "%s disable %s",
			 win->name, current->comm);

	if (state)
		old_pstate = drm_atomic_get_old_plane_state(state, plane);
	if (old_pstate && !old_pstate->crtc)
		return;

	spin_lock(&vop2->reg_lock);
	if (old_pstate)
		pstate = old_pstate;
	else
		pstate = plane->state;

	crtc = pstate->crtc;
	vp = to_vop2_video_port(crtc);

	vop2_win_disable(win, false);
	if (!vop2_sub_window(win))
		vp->enabled_win_mask &= ~BIT(win->phys_id);
	if (win->splice_win) {
		vop2_win_disable(win->splice_win, false);
		if (!vop2_sub_window(win->splice_win))
			vp->enabled_win_mask &= ~BIT(win->splice_win->phys_id);
	}

	spin_unlock(&vop2->reg_lock);
}

/*
 * The background value is 10 bit, convert from 8 bit to 10 bit here,
 * and the bit[31] is bg_en control bit.
 */
static void vop2_plane_setup_background(struct vop2 *vop2, struct vop2_win *win,
					struct drm_plane_state *pstate)
{
	struct vop2_plane_state *vpstate = to_vop2_plane_state(pstate);
	uint32_t r, g, b, bg_val;

	if (win->regs->background.mask == 0)
		return;

	if (vpstate->background == 0) {
		VOP_WIN_SET(vop2, win, background, 0);

		return;
	}

	r = (vpstate->background & 0xff0000) >> 16;
	g = (vpstate->background & 0xff00) >> 8;
	b = (vpstate->background & 0xff);
	r <<= 2;
	g <<= 2;
	b <<= 2;

	if (vop2->version >= VOP_VERSION_RK3572 && vop2_msmart_window(win)) {
		if (vpstate->msmart_data && vpstate->msmart_data->data)
			bg_val = BIT(31) | (r << 20) | (g << 10) | b;
		else
			bg_val = BIT(30) | (r << 20) | (g << 10) | b;
	} else {
		bg_val = BIT(31) | (r << 20) | (g << 10) | b;
	}

	VOP_WIN_SET(vop2, win, background, bg_val);
}

/*
 * The color key is 10 bit, so all format should
 * convert to 10 bit here.
 */
static void vop2_plane_setup_color_key(struct vop2 *vop2, struct vop2_win *win,
				       struct drm_plane_state *pstate)
{
	struct vop2_plane_state *vpstate = to_vop2_plane_state(pstate);
	struct drm_framebuffer *fb = pstate->fb;
	uint32_t color_key_en = 0;
	uint32_t color_key;
	uint32_t r = 0;
	uint32_t g = 0;
	uint32_t b = 0;

	if (!(vpstate->color_key & VOP_COLOR_KEY_MASK) || fb->format->is_yuv) {
		VOP_WIN_SET(vop2, win, color_key_en, 0);
		return;
	}

	switch (fb->format->format) {
	case DRM_FORMAT_RGB565:
	case DRM_FORMAT_BGR565:
		r = (vpstate->color_key & 0xf800) >> 11;
		g = (vpstate->color_key & 0x7e0) >> 5;
		b = (vpstate->color_key & 0x1f);
		r <<= 5;
		g <<= 4;
		b <<= 5;
		color_key_en = 1;
		break;
	case DRM_FORMAT_XRGB8888:
	case DRM_FORMAT_ARGB8888:
	case DRM_FORMAT_XBGR8888:
	case DRM_FORMAT_ABGR8888:
	case DRM_FORMAT_RGB888:
	case DRM_FORMAT_BGR888:
		r = (vpstate->color_key & 0xff0000) >> 16;
		g = (vpstate->color_key & 0xff00) >> 8;
		b = (vpstate->color_key & 0xff);
		r <<= 2;
		g <<= 2;
		b <<= 2;
		color_key_en = 1;
		break;
	}

	color_key = (r << 20) | (g << 10) | b;
	VOP_WIN_SET(vop2, win, color_key_en, color_key_en);
	VOP_WIN_SET(vop2, win, color_key, color_key);
}

static void vop2_calc_drm_rect_for_splice(struct vop2_plane_state *vpstate,
					  struct drm_rect *left_src, struct drm_rect *left_dst,
					  struct drm_rect *right_src, struct drm_rect *right_dst)
{
	struct drm_crtc *crtc = vpstate->base.crtc;
	struct drm_display_mode *mode = &crtc->state->adjusted_mode;
	struct drm_rect *dst = &vpstate->dest;
	struct drm_rect *src = &vpstate->src;
	u16 half_hdisplay = mode->crtc_hdisplay >> 1;
	int hscale = drm_rect_calc_hscale(src, dst, 0, INT_MAX);
	int dst_w = drm_rect_width(dst);
	int src_w = drm_rect_width(src) >> 16;
	int left_src_w, left_dst_w, right_dst_w;
	struct drm_plane_state *pstate = &vpstate->base;
	struct drm_framebuffer *fb = pstate->fb;

	left_dst_w = min_t(u16, half_hdisplay, dst->x2) - dst->x1;
	if (left_dst_w < 0)
		left_dst_w = 0;
	right_dst_w = dst_w - left_dst_w;

	if (!right_dst_w)
		left_src_w = src_w;
	else
		left_src_w = (left_dst_w * hscale) >> 16;

	/*
	 * Make sure the yrgb/uv mst of right win are byte aligned
	 * with full pixel.
	 */
	if (right_dst_w) {
		if (fb->format->format == DRM_FORMAT_NV15)
			left_src_w &= ~0x7;
		else if (fb->format->format == DRM_FORMAT_NV12)
			left_src_w &= ~0x1;
	}
	left_src->x1 = src->x1;
	left_src->x2 = src->x1 + (left_src_w << 16);
	left_dst->x1 = dst->x1;
	left_dst->x2 = dst->x1 + left_dst_w;
	right_src->x1 = left_src->x2;
	right_src->x2 = src->x2;
	right_dst->x1 = dst->x1 + left_dst_w - half_hdisplay;
	if (right_dst->x1 < 0)
		right_dst->x1 = 0;

	right_dst->x2 = right_dst->x1 + right_dst_w;

	left_src->y1 = src->y1;
	left_src->y2 = src->y2;
	left_dst->y1 = dst->y1;
	left_dst->y2 = dst->y2;
	right_src->y1 = src->y1;
	right_src->y2 = src->y2;
	right_dst->y1 = dst->y1;
	right_dst->y2 = dst->y2;
}

static void rk3588_vop2_win_cfg_axi(struct vop2_win *win)
{
	struct vop2 *vop2 = win->vop2;

	/*
	 * No need to set multi area sub windows as it
	 * share the same axi bus and read_id with main window.
	 */
	if (vop2_multi_area_sub_window(win))
		return;
	/*
	 * No need to set Cluster sub windows axi_id as it
	 * share the same axi bus with main window.
	 */
	if (!vop2_cluster_sub_window(win))
		VOP_WIN_SET(vop2, win, axi_id, win->axi_id);
	VOP_WIN_SET(vop2, win, axi_yrgb_id, win->axi_yrgb_id);
	VOP_WIN_SET(vop2, win, axi_uv_id, win->axi_uv_id);
}

static void vop3_dci_config(struct vop2_win *win, struct vop2_plane_state *vpstate)
{
	struct drm_plane_state *pstate = &vpstate->base;
	struct drm_crtc *crtc = pstate->crtc;
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = win->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_win_data *win_data = &vop2_data->win[win->win_id];
	struct rockchip_gem_object *dci_gem_obj;
	struct dci_data *dci_data;
	struct drm_rect *src = &vpstate->src;
	struct post_csc_convert_mode convert_mode = {};
	struct post_csc_coef csc_coef = {};
	u32 *dci_lut_kvaddr;
	dma_addr_t dci_lut_mst;
	u16 blk_size_h, blk_size_v;
	u16 blk_offset_h, blk_offset_v;
	u16 pix_region_start_h, pix_region_start_v;
	u32 blk_size_fix;
	u32 blk_size_hor_half, blk_size_ver_half;
	u8 dw, dh;
	enum vop_csc_format plane_csc_mode;

	if (!vpstate->dci_data || !vpstate->dci_data->data || vp->bypass_mode) {
		VOP_CLUSTER_SET(vop2, win, dci_en, 0);
		vpstate->dci_en = false;
		return;
	}

	if (!win->dci_lut_gem_obj) {
		dci_gem_obj = rockchip_gem_create_object(win->vop2->drm_dev,
			ROCKCHIP_VOP_DCI_LUT_LENGTH, true, 0);
		if (IS_ERR(dci_gem_obj)) {
			DRM_ERROR("create dci lut obj failed\n");
			return;
		}
		win->dci_lut_gem_obj = dci_gem_obj;
	}

	dci_data = (struct dci_data *)vpstate->dci_data->data;

	if (!dci_data->dci_en) {
		VOP_CLUSTER_SET(vop2, win, dci_en, 0);
		vpstate->dci_en = false;
		return;
	}

	dw = src->x1;
	dh = src->y1;
	blk_size_h = (dci_data->blk_size_h_ratio * dci_data->dci_act_w + 512) >> 10;
	blk_size_v = (dci_data->blk_size_v_ratio * dci_data->dci_act_h + 512) >> 10;

	blk_size_fix = DIV_ROUND_CLOSEST((1 << 25), ((blk_size_h - 1) * (blk_size_v - 1)));
	blk_size_hor_half = DIV_ROUND_CLOSEST(blk_size_h, 2);
	blk_size_ver_half = DIV_ROUND_CLOSEST(blk_size_v, 2);

	if (dw < blk_size_hor_half)
		pix_region_start_h = 0;
	else
		pix_region_start_h =
			DIV_ROUND_DOWN_ULL((u64)(dw - blk_size_hor_half), blk_size_h) + 1;

	if (dh < blk_size_ver_half)
		pix_region_start_v = 0;
	else
		pix_region_start_v =
			DIV_ROUND_DOWN_ULL((u64)(dh - blk_size_ver_half), blk_size_v) + 1;

	blk_offset_h = dw - blk_size_hor_half - ((pix_region_start_h - 1) * blk_size_h);
	blk_offset_v = dh - blk_size_ver_half - ((pix_region_start_v - 1) * blk_size_v);

	dci_lut_kvaddr = (u32 *)win->dci_lut_gem_obj->kvaddr;
	dci_lut_mst = win->dci_lut_gem_obj->dma_addr;

	memcpy(dci_lut_kvaddr, dci_data->dci_lut_data, ROCKCHIP_VOP_DCI_LUT_LENGTH);

	VOP_CLUSTER_SET64(vop2, win, dci_dma_mst, dci_lut_mst);
	/* dci dma rid */
	VOP_CLUSTER_SET(vop2, win, dci_dma_rid, win_data->dci_rid_id);
	VOP_CLUSTER_SET(vop2, win, dci_dma_rlen, 0);

	VOP_CLUSTER_SET(vop2, win, blk_size_h, blk_size_h);
	VOP_CLUSTER_SET(vop2, win, blk_size_v, blk_size_v);

	VOP_CLUSTER_SET(vop2, win, blk_offset_h, blk_offset_h);
	VOP_CLUSTER_SET(vop2, win, blk_offset_v, blk_offset_v);

	VOP_CLUSTER_SET(vop2, win, pix_region_start_h, pix_region_start_h);
	VOP_CLUSTER_SET(vop2, win, pix_region_start_v, pix_region_start_v);

	VOP_CLUSTER_SET(vop2, win, blk_size_fix, blk_size_fix);

	VOP_CLUSTER_SET(vop2, win, sat_adj_zero, dci_data->adj0 & 0xffff);
	VOP_CLUSTER_SET(vop2, win, sat_adj_thr, (dci_data->adj0 >> 16) & 0xffff);
	VOP_CLUSTER_SET(vop2, win, sat_adj_k, dci_data->adj1 & 0xffff);
	VOP_CLUSTER_SET(vop2, win, sat_w, (dci_data->adj1 >> 16) & 0x7f);

	if (!win->dci_csc_coe_offset) {
		plane_csc_mode = vop2_convert_csc_mode(pstate->color_encoding, pstate->color_range,
						       CSC_10BIT_DEPTH);

		VOP_CLUSTER_SET(vop2, win, csc_range, vop2_is_full_range_csc_mode(plane_csc_mode));
	} else {
		convert_mode.is_input_full_range =
			pstate->color_range == DRM_COLOR_YCBCR_FULL_RANGE ? true : false;
		convert_mode.is_output_full_range = true;
		convert_mode.input_color_encoding = pstate->color_encoding;
		convert_mode.output_color_encoding = convert_mode.input_color_encoding;
		convert_mode.is_input_yuv = pstate->fb->format->is_yuv;
		convert_mode.is_output_yuv = true;
		convert_mode.pixel_depth = 10;
		convert_mode.coef_precision = 10;
		convert_mode.plat = vop2->version;
		convert_mode.swap_channels = 0;

		rockchip_calc_post_csc(NULL, &csc_coef, &convert_mode);

		vop2_load_csc_coe(vop2, win->dci_csc_coe_offset, &csc_coef);
	}

	VOP_CLUSTER_SET(vop2, win, uv_adjust_en, dci_data->uv_adj);
	VOP_CLUSTER_SET(vop2, win, dci_en, 1);
	vpstate->dci_en = true;

	VOP_CTRL_SET(vop2, lut_dma_en, 1);
}

static int vop3_msmart_grid_cmp(const void *a, const void *b)
{
	const struct rockchip_vop_msmart_grid *grid_a = a;
	const struct rockchip_vop_msmart_grid *grid_b = b;

	if (grid_a->dst_y != grid_b->dst_y)
		return grid_a->dst_y - grid_b->dst_y;
	else
		return grid_a->dst_x - grid_b->dst_x;
}

static int vop3_msmart_grid_update(struct drm_plane *plane, struct drm_plane_state *pstate)
{
	struct vop2_plane_state *vpstate = to_vop2_plane_state(pstate);
	struct vop2_win *win = to_vop2_win(plane);
	struct vop2 *vop2 = win->vop2;
	struct rockchip_gem_object *reg_gem_obj;
	struct rockchip_vop_msmart_grid *grid;
	struct drm_gem_object *obj, *uv_obj;
	struct rockchip_gem_object *rk_obj, *rk_uv_obj;
	struct drm_framebuffer *fb;
	struct msmart_data *msmart_data = vpstate->msmart_data->data;
	u32 *msmart_lut_kvaddr;
	dma_addr_t msmart_lut_mst;
	uint32_t stride, uv_stride = 0;
	uint32_t actual_w, actual_h;
	unsigned long offset;
	int hsub;
	int vsub;
	int i = 0;

	if (!win->msmart_reg_gem_obj[win->msmart_reg_cfg_count % 2]) {
		reg_gem_obj = rockchip_gem_create_object(vop2->drm_dev,
			ROCKCHIP_VOP_MSMART_LUT_LENGTH, true, 0);
		if (IS_ERR(reg_gem_obj)) {
			DRM_ERROR("create msmart lut obj failed\n");
			return -EINVAL;
		}
		win->msmart_reg_gem_obj[win->msmart_reg_cfg_count % 2] = reg_gem_obj;
	}

	msmart_lut_kvaddr = (u32 *)win->msmart_reg_gem_obj[win->msmart_reg_cfg_count % 2]->kvaddr;
	msmart_lut_mst = win->msmart_reg_gem_obj[win->msmart_reg_cfg_count % 2]->dma_addr;
	win->msmart_reg_cfg_count++;

	sort(msmart_data->grid, msmart_data->active_grid_num,
	     sizeof(struct rockchip_vop_msmart_grid), vop3_msmart_grid_cmp, NULL);
	for (i = 0; i <  msmart_data->active_grid_num; i++) {
		grid = &msmart_data->grid[i];
		fb = drm_framebuffer_lookup(plane->dev, NULL, grid->fb_id);

		actual_w = grid->src_w >> 16;
		actual_h = grid->src_h >> 16;

		obj = fb->obj[0];
		rk_obj = to_rockchip_obj(obj);

		if (fb->format->char_per_block[0] == 0)
			offset = ALIGN_DOWN(grid->src_x >> 16, 1) * fb->format->cpp[0];
		else
			offset = drm_format_info_min_pitch(fb->format, 0,
							   ALIGN_DOWN(grid->src_x >> 16, 1));
		if (vpstate->ymirror_en)
			offset += (((grid->src_y + grid->src_h) >> 16) - 1) *
				  fb->pitches[0];
		else
			offset += ALIGN_DOWN(grid->src_y >> 16, 1) * fb->pitches[0];
		msmart_lut_kvaddr[0] = rk_obj->dma_addr + offset + fb->offsets[0];
		stride = DIV_ROUND_UP(fb->pitches[0], 4);
		if (rockchip_drm_format_info_has_uv_plane(fb->format)) {
			hsub = fb->format->hsub;
			vsub = fb->format->vsub;
			if (fb->format->char_per_block[0] == 0) {
				offset = ALIGN_DOWN(grid->src_x >> 16, 1) *
					 fb->format->cpp[1] / hsub;
			} else {
				offset = drm_format_info_min_pitch(fb->format, 1,
						ALIGN_DOWN(grid->src_x >> 16, 1));
				offset /= hsub;
			}
			offset += ALIGN_DOWN(grid->src_y >> 16, 1) * fb->pitches[1] / vsub;
			if (vpstate->ymirror_en && !vpstate->afbc_en)
				offset += fb->pitches[1] * ((grid->src_h >> 16) - vsub)  / vsub;
			uv_obj = fb->obj[1];
			rk_uv_obj = to_rockchip_obj(uv_obj);
			msmart_lut_kvaddr[1] = rk_uv_obj->dma_addr + offset + fb->offsets[1];
			uv_stride = DIV_ROUND_UP(fb->pitches[1], 4);
		} else {
			msmart_lut_kvaddr[1] = 0;
			uv_stride = 0;
		}

		msmart_lut_kvaddr[2] = ((uv_stride & 0xffff) << 16) | (stride & 0xffff);
		msmart_lut_kvaddr[3] = ((actual_h - 1) << 16) | (actual_w - 1);
		msmart_lut_kvaddr[4] = 0;
		msmart_lut_kvaddr[5] = (grid->dst_y << 16) | grid->dst_x;
		rockchip_drm_dbg(vop2->dev, VOP_DEBUG_PLANE,
				 "grid%d cfg dump: %08x, %08x, %08x, %08x, %08x, %08x\n", i,
				 msmart_lut_kvaddr[0], msmart_lut_kvaddr[1], msmart_lut_kvaddr[2],
				 msmart_lut_kvaddr[3], msmart_lut_kvaddr[4], msmart_lut_kvaddr[5]);
		msmart_lut_kvaddr += 6;

		drm_framebuffer_put(fb);
	}

	VOP_WIN_SET(vop2, win, multi_grid_en, 1);
	VOP_WIN_SET(vop2, win, multi_grid_num, msmart_data->active_grid_num - 1);
	VOP_WIN_SET64(vop2, win, multi_grid_mst, msmart_lut_mst);

	return 0;
}

static struct vop2_win *vop2_mirror_win_get_src(struct vop2_win *win)
{
	static const struct {
		const char *mirror;
		const char *main;
	} mirror_map[] = {
		{ "Cluster1-win0", "Cluster0-win0" },
		{ "Cluster1-win1", "Cluster0-win1" },
		{ "Esmart1-win0",  "Esmart0-win0"  },
		{ "Esmart1-win1",  "Esmart0-win1"  },
		{ "Esmart1-win2",  "Esmart0-win2"  },
		{ "Esmart1-win3",  "Esmart0-win3"  },
		{ "Smart1-win0",   "Smart0-win0"   },
		{ "Smart1-win1",   "Smart0-win1"   },
		{ "Smart1-win2",   "Smart0-win2"   },
		{ "Smart1-win3",   "Smart0-win3"   },
	};
	struct vop2 *vop2 = win->vop2;
	int i;

	if (!vop2_is_mirror_win(win))
		return NULL;

	for (i = 0; i < ARRAY_SIZE(mirror_map); i++) {
		if (!strcmp(win->name, mirror_map[i].mirror))
			return vop2_find_win_by_name(vop2, mirror_map[i].main);
	}

	return NULL;
}

static void vop2_win_atomic_update(struct vop2_win *win, struct drm_rect *src, struct drm_rect *dst,
				   struct drm_plane_state *pstate)
{
	struct drm_crtc *crtc = pstate->crtc;
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2_plane_state *vpstate = to_vop2_plane_state(pstate);
	struct drm_display_mode *adjusted_mode = &crtc->state->adjusted_mode;
	struct vop2 *vop2 = win->vop2;
	struct drm_framebuffer *fb = pstate->fb;
	struct drm_rect *left_src = &vpstate->src;
	uint32_t bpp = rockchip_drm_get_bpp(fb->format);
	uint32_t actual_w, actual_h, dsp_w, dsp_h;
	uint32_t dsp_stx, dsp_sty;
	uint32_t act_info, dsp_info, dsp_st;
	uint32_t format, check_size;
	uint32_t afbc_format;
	uint32_t rb_swap;
	uint32_t uv_swap;
	uint32_t afbc_half_block_en;
	uint32_t afbc_tile_num;
	uint32_t lb_mode;
	uint32_t stride, uv_stride = 0;
	uint32_t transform_offset;
	/* offset of the right window in splice mode */
	uint32_t splice_pixel_offset = 0;
	uint32_t splice_yrgb_offset = 0;
	uint32_t splice_uv_offset = 0;
	uint32_t afbc_xoffset;
	uint32_t hsub;
	dma_addr_t yrgb_mst;
	dma_addr_t uv_mst;
	bool dither_up, y2r_path_sel = false, rg_swap = false;
	bool tile_4x4_m0 = vpstate->tiled_en == ROCKCHIP_TILED_BLOCK_SIZE_4x4_MODE0 ? true : false;

	actual_w = drm_rect_width(src) >> 16;
	actual_h = drm_rect_height(src) >> 16;

	if (!actual_w || !actual_h || !bpp) {
		vop2_win_disable(win, true);
		return;
	}

	dsp_w = drm_rect_width(dst);
	/*
	 * This win is for the right part of the plane,
	 * we need calculate the fb offset for it.
	 */
	if (win->splice_mode_right) {
		splice_pixel_offset = (src->x1 - left_src->x1) >> 16;
		splice_yrgb_offset = drm_format_info_min_pitch(fb->format, 0, splice_pixel_offset);
		if (rockchip_drm_format_info_has_uv_plane(fb->format)) {
			hsub = fb->format->hsub;
			splice_uv_offset = drm_format_info_min_pitch(fb->format, 1, splice_pixel_offset / hsub);
		}
	}

	if (dst->x1 + dsp_w > adjusted_mode->crtc_hdisplay) {
		DRM_ERROR("vp%d %s dest->x1[%d] + dsp_w[%d] exceed mode hdisplay[%d]\n",
			  vp->id, win->name, dst->x1, dsp_w, adjusted_mode->crtc_hdisplay);
		dsp_w = adjusted_mode->crtc_hdisplay - dst->x1;
		if (dsp_w < 4)
			dsp_w = 4;
		actual_w = dsp_w * actual_w / drm_rect_width(dst);
	}
	dsp_h = drm_rect_height(dst);
	check_size = adjusted_mode->flags & DRM_MODE_FLAG_INTERLACE ? adjusted_mode->vdisplay : adjusted_mode->crtc_vdisplay;
	if (dst->y1 + dsp_h > check_size) {
		DRM_ERROR("vp%d %s dest->y1[%d] + dsp_h[%d] exceed mode vdisplay[%d]\n",
			  vp->id, win->name, dst->y1, dsp_h, adjusted_mode->crtc_vdisplay);
		dsp_h = adjusted_mode->crtc_vdisplay - dst->y1;
		if (dsp_h < 4)
			dsp_h = 4;
		actual_h = dsp_h * actual_h / drm_rect_height(dst);
	}

	/*
	 * Workaround only for rk3568 vop
	 */
	if (vop2->version == VOP_VERSION_RK3568) {
		/*
		 * This is workaround solution for IC design:
		 * esmart can't support scale down when actual_w % 16 == 1;
		 * esmart can't support scale down when dsp_w % 2 == 1;
		 * esmart actual_w should align as 4 pixel when is linear 10 bit yuv format;
		 *
		 * cluster actual_w should align as 4 pixel when enable afbc;
		 */
		if (!vop2_cluster_window(win)) {
			if (actual_w > dsp_w && (actual_w & 0xf) == 1) {
				DRM_WARN("vp%d %s act_w[%d] MODE 16 == 1 at scale down mode\n", vp->id, win->name, actual_w);
				actual_w -= 1;
			}
			if (actual_w > dsp_w && (dsp_w & 0x1) == 1) {
				DRM_WARN("vp%d %s dsp_w[%d] MODE 2 == 1 at scale down mode\n", vp->id, win->name, dsp_w);
				dsp_w -= 1;
			}
		}

		if (vop2_cluster_window(win) && actual_w % 4) {
			DRM_WARN("vp%d %s actual_w[%d] should align as 4 pixel when enable afbc\n",
				 vp->id, win->name, actual_w);
			actual_w = ALIGN_DOWN(actual_w, 4);
		}
	}

	/*
	 * At RK356X/RK3588/RK3562/RK3528 linear 10bit yuv format actual_w should align as 4 pixel,
	 * from RK3576 linear 10bit yuv format actual_w should align as 2 pixel.
	 */
	if (is_linear_10bit_yuv(fb->format->format)) {
		if (vop2->version < VOP_VERSION_RK3576 && actual_w & 0x3) {
			DRM_WARN("vp%d %s actual_w[%d] should align as 4 pixel when is linear 10 bit yuv format\n", vp->id, win->name, actual_w);
			actual_w = ALIGN_DOWN(actual_w, 4);
		} else if (vop2->version >= VOP_VERSION_RK3576 && actual_w & 0x1) {
			DRM_WARN("vp%d %s actual_w[%d] should align as 2 pixel when is linear 10 bit yuv format\n", vp->id, win->name, actual_w);
			actual_w = ALIGN_DOWN(actual_w, 2);
		}
	}

	act_info = (actual_h - 1) << 16 | ((actual_w - 1) & 0xffff);
	dsp_info = (dsp_h - 1) << 16 | ((dsp_w - 1) & 0xffff);
	stride = DIV_ROUND_UP(fb->pitches[0], 4);
	dsp_stx = dst->x1;
	dsp_sty = dst->y1;
	dsp_st = dsp_sty << 16 | (dsp_stx & 0xffff);

	if (vpstate->tiled_en) {
		if (is_vop3(vop2))
			format = vop3_convert_tiled_format(fb->format->format, vpstate->tiled_en);
		else
			format = vop2_convert_tiled_format(fb->format->format);
	} else {
		if (vop2_cluster_window(win))
			format = vop2_convert_cluster_format(fb->format->format);
		else
			format = vop2_convert_format(fb->format->format);
	}

	/*
	 * The plane CSC mode setting depends on the value of
	 * vpstate->dci_en (set by vop3_dci_config). Therefore,
	 * vop2_plane_setup_csc_mode must be kept after vop3_dci_config.
	 */
	if (win->feature & WIN_FEATURE_DCI)
		vop3_dci_config(win, vpstate);

	vop2_plane_setup_csc_mode(vp, vpstate);

	afbc_half_block_en = vop2_afbc_half_block_enable(vop2, vpstate);

	vop2_win_enable(win);
	spin_lock(&vop2->reg_lock);
	rockchip_drm_dbg_thread_info(vop2->dev, VOP_DEBUG_PLANE,
				     "vp%d update %s[%dx%d@(%d, %d)->%dx%d@(%d, %d)] zpos[%d] fmt[%p4cc%s] addr[%pad] fb_size[0x%zx]",
				     vp->id, win->name,
				     actual_w, actual_h, src->x1 >> 16, src->y1 >> 16,
				     dsp_w, dsp_h, dsp_stx, dsp_sty, vpstate->zpos,
				     &fb->format->format, rockchip_drm_modifier_to_string(fb->modifier),
				     &vpstate->yrgb_mst, vpstate->fb_size);

	if (vop2->version != VOP_VERSION_RK3568)
		rk3588_vop2_win_cfg_axi(win);

	if (is_vop3(vop2)) {
		if (!win->parent && vop2_multi_area_window(win))
			VOP_WIN_SET(vop2, win, scale_engine_num, win->scale_engine_num);

		/* Only esmart win0 and cluster win0 need to enter config vp id and win dly num */
		if (!win->parent && !vop2_cluster_sub_window(win)) {
			VOP_CTRL_SET(vop2, win_vp_id[win->phys_id], vp->id);
			VOP_CTRL_SET(vop2, win_dly[win->phys_id], win->dly_num);
		}

		/* Merge esmart1/3/msmart1 from vp1 post to vp0 */
		if (vop2->data->vp[vp->id].ovl_regs->extra_mix_regs &&
		    !win->parent && is_extra_layer(vop2, win))
			VOP_CTRL_SET(vop2, win_vp_id[win->phys_id], 1);
	}

	if (vpstate->afbc_en) {
		u8 block_w = IS_ROCKCHIP_RFBC_MOD(fb->modifier) ? 64 : fb->modifier & AFBC_FORMAT_MOD_BLOCK_SIZE_32x8 ? 32 : 16;

		/* the afbc superblock is 16 x 16 */
		afbc_format = vop2_convert_afbc_format(fb->format->format);
		/* Enable color transform for YTR */
		if (fb->modifier & AFBC_FORMAT_MOD_YTR)
			afbc_format |= (1 << 4);

		/* The right win should have a src  offset in splice mode */
		afbc_xoffset = (src->x1 >> 16);
		afbc_tile_num = ALIGN(actual_w + afbc_xoffset % block_w, block_w) / block_w;
		/* AFBC pic_vir_width is count by pixel, this is different
		 * with WIN_VIR_STRIDE.
		 */
		stride = (fb->pitches[0] << 3) / bpp;
		if ((stride & (block_w - 1)) &&
		    (vpstate->xmirror_en || vpstate->rotate_90_en || vpstate->rotate_270_en))
			DRM_ERROR("vp%d %s stride[%d] must align as 64 pixel when enable xmirror/rotate_90/rotate_270[0x%x]\n",
				  vp->id, win->name, stride, pstate->rotation);
		/* It's for head stride, each head size is 16 byte */
		stride = ALIGN(stride, block_w) / block_w * 16;
		rb_swap = vop2_afbc_rb_swap(fb->format->format);
		uv_swap = vop2_afbc_uv_swap(fb->format->format);
		vpstate->afbc_half_block_en = afbc_half_block_en;

		transform_offset = vop2_afbc_transform_offset(vop2, vpstate, splice_pixel_offset);
		VOP_CLUSTER_SET(vop2, win, afbc_enable, 1);
		VOP_AFBC_SET(vop2, win, format, afbc_format);
		VOP_AFBC_SET(vop2, win, rb_swap, rb_swap);
		VOP_AFBC_SET(vop2, win, uv_swap, uv_swap);

		if (vop2->version == VOP_VERSION_RK3568)
			VOP_AFBC_SET(vop2, win, auto_gating_en, 0);
		else
			VOP_AFBC_SET(vop2, win, auto_gating_en, 1);
		if (fb->modifier & AFBC_FORMAT_MOD_SPLIT)
			VOP_AFBC_SET(vop2, win, block_split_en, 1);
		else
			VOP_AFBC_SET(vop2, win, block_split_en, 0);
		VOP_AFBC_SET64(vop2, win, hdr_ptr, vpstate->yrgb_mst);
		if (win->source_win)
			VOP_AFBC_SET64(vop2, win->source_win, hdr_ptr, vpstate->yrgb_mst);
		VOP_AFBC_SET(vop2, win, pic_size, act_info);
		VOP_AFBC_SET(vop2, win, transform_offset, transform_offset);
		if (is_vop3(vop2) && vop2->version != VOP_VERSION_RK3528 && vpstate->ymirror_en)
			VOP_AFBC_SET(vop2, win, pic_offset, (afbc_xoffset | ((src->y2 >> 16) - 1) << 16));
		else
			VOP_AFBC_SET(vop2, win, pic_offset, (afbc_xoffset | src->y1));
		VOP_AFBC_SET(vop2, win, dsp_offset, (dst->x1 | (dst->y1 << 16)));
		VOP_AFBC_SET(vop2, win, pic_vir_width, stride);
		VOP_AFBC_SET(vop2, win, tile_num, afbc_tile_num);
		VOP_AFBC_SET(vop2, win, xmirror, vpstate->xmirror_en);
		VOP_AFBC_SET(vop2, win, ymirror, vpstate->ymirror_en);
		VOP_AFBC_SET(vop2, win, rotate_270, vpstate->rotate_270_en);
		VOP_AFBC_SET(vop2, win, rotate_90, vpstate->rotate_90_en);

		VOP_AFBC_SET(vop2, win, pld_offset_en, 1); /* use relative address by default */
		VOP_AFBC_SET64(vop2, win, pld_ptr_offset, vpstate->yrgb_mst);
		VOP_AFBC_SET(vop2, win, pld_range_en, 1);
		VOP_AFBC_SET(vop2, win, pld_ptr_range, vpstate->fb_size);
		VOP_AFBC_SET(vop2, win, compress_mode,
			     block_w == 32 ? BIT(AFBC_32X8) : BIT(RFBC_64X4));
	} else {
		VOP_CLUSTER_SET(vop2, win, afbc_enable, 0);
		transform_offset = vop2_tile_transform_offset(vpstate, vpstate->tiled_en);
		VOP_AFBC_SET(vop2, win, transform_offset, transform_offset);
		VOP_WIN_SET(vop2, win, ymirror, vpstate->ymirror_en);
		VOP_WIN_SET(vop2, win, xmirror, vpstate->xmirror_en);
	}

	if (vpstate->rotate_90_en || vpstate->rotate_270_en) {
		act_info = swahw32(act_info);
		actual_w = drm_rect_height(src) >> 16;
		actual_h = drm_rect_width(src) >> 16;
	}

	yrgb_mst = vpstate->yrgb_mst + splice_yrgb_offset;
	uv_mst = vpstate->uv_mst + splice_uv_offset;
	/* rk3588 should set half_blocK_en to 1 in line and tile mode */
	VOP_AFBC_SET(vop2, win, half_block_en, afbc_half_block_en);

	if (win->alpha_map_prop) {
		u32 alpha_map_en = vpstate->alpha_map ? true : false;
		u32 alpha_map_val = vpstate->alpha_map & 0xffff;

		VOP_WIN_SET(vop2, win, alpha_map_en, alpha_map_en);
		VOP_WIN_SET(vop2, win, alpha_map_val, alpha_map_val);
	}

	if (vop2_msmart_window(win)) {
		if (vpstate->msmart_data && vpstate->msmart_data->data) {
			vop3_msmart_grid_update(&win->base, pstate);
		} else {
			/*
			 * In multi mode switch to single mode,
			 * All the grid 0 register should config
			 * before disable multi grid.
			 */
			VOP_WIN_SET(vop2, win, multi_grid_en, 0);
			VOP_WIN_SET(vop2, win, multi_grid_num, 0);
		}
		VOP_WIN_SET(vop2, win, grid0_act_info, act_info);
		VOP_WIN_SET(vop2, win, frm_reset_en, 1);
	}

	VOP_WIN_SET64(vop2, win, yrgb_mst, yrgb_mst);
	if (win->source_win)
		VOP_WIN_SET64(vop2, win->source_win, yrgb_mst, yrgb_mst);

	rb_swap = vop2_win_rb_swap(fb->format->format);
	uv_swap = vop2_win_uv_swap(fb->format->format);
	if (vpstate->tiled_en) {
		uv_swap = 1;
		if (vpstate->tiled_en == ROCKCHIP_TILED_BLOCK_SIZE_8x8)
			stride <<= 3;
		else
			stride <<= 2;
	}

	if (!vpstate->afbc_en && fb->format->format == DRM_FORMAT_VUY888) {
		struct rockchip_crtc_state *state = to_rockchip_crtc_state(crtc->state);

		/*
		 * The IC design VU24 reuses the logic of RB24, so need to do some
		 * special swap and force enable y2r when is at rgb overlay
		 */
		if (state->yuv_overlay) {
			rb_swap = 1;
			rg_swap = 0;
		} else {
			rb_swap = 0;
			rg_swap = 1;
			y2r_path_sel = true;
		}
		format = VOP2_FMT_RGB888_YUV444;
	}

	if ((win->feature & WIN_FEATURE_DCI) && vpstate->dci_data)
		y2r_path_sel = true;

	VOP_WIN_SET(vop2, win, rb_swap, rb_swap);
	VOP_WIN_SET(vop2, win, rg_swap, rg_swap);
	VOP_WIN_SET(vop2, win, uv_swap, uv_swap);
	/*
	 * csc path and csc function are different. The choice of csc path is
	 * determined by the actual color of the csc input. If input color is
	 * in yuv format, y2r path must be selected. Whether actual r2y/y2r
	 * function is enabled depends on the input and output of the csc.
	 */
	VOP_WIN_SET(vop2, win, csc_y2r_path_sel, y2r_path_sel);
	VOP_WIN_SET(vop2, win, format, format);
	VOP_WIN_SET(vop2, win, format_argb1555, is_argb1555_format(fb->format->format));

	if (rockchip_drm_format_info_has_uv_plane(fb->format)) {
		uv_stride = DIV_ROUND_UP(fb->pitches[1], 4);
		if (vpstate->tiled_en) {
			int vsub = fb->format->vsub;

			if (vpstate->tiled_en == ROCKCHIP_TILED_BLOCK_SIZE_8x8)
				uv_stride = uv_stride * 8 / vsub;
			else
				uv_stride = uv_stride * 4 / vsub;
			VOP_WIN_SET(vop2, win, tile_mode, tile_4x4_m0);
		}

		VOP_WIN_SET(vop2, win, uv_vir, uv_stride);
		VOP_WIN_SET64(vop2, win, uv_mst, uv_mst);
		if (win->source_win)
			VOP_WIN_SET64(vop2, win->source_win, uv_mst, uv_mst);
	}

	/* tile 4x4 m0 format, y and uv is packed together */
	if (tile_4x4_m0)
		VOP_WIN_SET(vop2, win, yrgb_vir, stride + uv_stride);
	else
		VOP_WIN_SET(vop2, win, yrgb_vir, stride);

	vop2_setup_scale(vop2, win, actual_w, actual_h, dsp_w, dsp_h, pstate);
	vop2_plane_setup_background(vop2, win, pstate);
	vop2_plane_setup_color_key(vop2, win, pstate);
	VOP_WIN_SET(vop2, win, act_info, act_info);
	VOP_WIN_SET(vop2, win, dsp_info, dsp_info);
	VOP_WIN_SET(vop2, win, dsp_st, dsp_st);

	VOP_WIN_SET(vop2, win, y2r_en, vpstate->y2r_en);
	VOP_WIN_SET(vop2, win, r2y_en, vpstate->r2y_en);
	VOP_WIN_SET(vop2, win, csc_mode, vpstate->csc_mode);

	if (win->csc_coe_offset && (vpstate->y2r_en || vpstate->r2y_en))
		vop2_load_csc_coe(vop2, win->csc_coe_offset, &vpstate->csc_coef);

	if (win->feature & WIN_FEATURE_Y2R_13BIT_DEPTH && !vop2_cluster_window(win))
		VOP_WIN_SET(vop2, win, csc_13bit_en, !!(vpstate->csc_mode & CSC_BT709L_13BIT));

	dither_up = vop2_win_dither_up(fb->format->format);
	VOP_WIN_SET(vop2, win, dither_up, dither_up);

	VOP_WIN_SET(vop2, win, enable, 1);
	if (!vop2_sub_window(win))
		vp->enabled_win_mask |= BIT(win->phys_id);
	if (vop2_cluster_window(win)) {
		lb_mode = vop2_get_cluster_lb_mode(win, vpstate);
		VOP_CLUSTER_SET(vop2, win, lb_mode, lb_mode);
		VOP_CLUSTER_SET(vop2, win, scl_lb_mode, lb_mode == 1 ? 3 : 0);
		VOP_CLUSTER_SET(vop2, win, enable, 1);
		if (crtc->crc.opened && vp->crc_source_win == win) {
			/* When cluster plane crc is used, frm_reset_en should set to 0 */
			if (!vop2_cluster_sub_window(win))
				VOP_WIN_SET(vop2, win, frm_reset_en, 0);
		} else {
			if (!vop2_cluster_sub_window(win))
				VOP_WIN_SET(vop2, win, frm_reset_en, 1);
		}
		VOP_CLUSTER_SET(vop2, win, dma_stride_4k_disable, 1);
	} else if (vop2_msmart_window(win)) {
		if (crtc->crc.opened && vp->crc_source_win == win)
			if (vpstate->msmart_data && vpstate->msmart_data->data)
				DRM_WARN_ONCE("CRC can not work with msmart in multi mode!\n");
	}

	if (!vop2_cluster_sub_window(win) && !vop2_multi_area_sub_window(win)) {
		if (vp->reserved_plane_phy_id != ROCKCHIP_VOP2_PHY_ID_INVALID) {
			if (vop2->version < VOP_VERSION_RK3572)
				vp->win_cfg_done_bits |= BIT(win->reg_done_bit);
			else
				VOP_WIN_SET(vop2, win, win_cfg_done, 1);
		}
	}
	spin_unlock(&vop2->reg_lock);
}

static void vop2_plane_atomic_update(struct drm_plane *plane, struct drm_atomic_state *state)
{
	struct drm_plane_state *pstate = plane->state;
	struct drm_crtc *crtc = pstate->crtc;
	struct vop2_win *win = to_vop2_win(plane);
	struct vop2_win *splice_win;
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2_plane_state *vpstate = to_vop2_plane_state(pstate);
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct drm_framebuffer *fb = pstate->fb;
	struct vop2 *vop2 = win->vop2;
	struct drm_rect wsrc;
	struct drm_rect wdst;
	/* right part in splice mode */
	struct drm_rect right_wsrc;
	struct drm_rect right_wdst;

	/*
	 * can't update plane when vop2 is disabled.
	 */
	if (WARN_ON(!crtc))
		return;

	if (WARN_ON(!vop2->is_enabled))
		return;

	if (!pstate->visible) {
		vop2_plane_atomic_disable(plane, state);
		return;
	}

	/*
	 * RK3572 Cluster0 and Cluster1 share a single AFBC decoder.
	 * Cluster1 with afbc format should not be enabled before Cluster0.
	 */
	if (vop2->version == VOP_VERSION_RK3572 && !vop2->disable_afbc_mask) {
		struct vop2_win *cluster0_win = vop2_find_win_by_phys_id(vop2, ROCKCHIP_VOP2_CLUSTER0);

		if ((win->phys_id == ROCKCHIP_VOP2_CLUSTER1 && vpstate->afbc_en) &&
		    (cluster0_win && !VOP_WIN_GET(vop2, cluster0_win, enable)) &&
		    !(vp->win_mask & BIT(ROCKCHIP_VOP2_CLUSTER0)) && vop2->cluster_once_enabled == false)
			DRM_WARN("Cluster1 should not be enabled before Cluster0\n");

		if (win->phys_id == ROCKCHIP_VOP2_CLUSTER0 && vpstate->afbc_en)
			vop2->cluster_once_enabled = true;
	}

	/*
	 * This means this window is moved from another vp
	 * so the VOP2_PORT_SEL register is changed and
	 * take effect by vop2_wait_for_port_mux_done
	 * in this commit. so we can continue configure
	 * the window and report vsync
	 */
	if (win->old_vp_mask != win->vp_mask) {
		win->old_vp_mask = win->vp_mask;
		if (!is_vop3(vop2))
			vp->skip_vsync = false;
	}

	if (vcstate->splice_mode) {
		rockchip_drm_dbg_thread_info(vop2->dev, VOP_DEBUG_PLANE,
					     "vp%d update %s[%dx%d@(%d, %d)->%dx%d@(%d, %d)] zpos[%d] fmt[%p4cc%s] addr[%pad] fb_size[0x%zx]",
					     vp->id, win->name,
					     drm_rect_width(&vpstate->src) >> 16,
					     drm_rect_height(&vpstate->src) >> 16,
					     vpstate->src.x1 >> 16, vpstate->src.y1 >> 16,
					     drm_rect_width(&vpstate->dest), drm_rect_height(&vpstate->dest),
					     vpstate->dest.x1, vpstate->dest.y1, vpstate->zpos,
					     &fb->format->format,
					     rockchip_drm_modifier_to_string(fb->modifier), &vpstate->yrgb_mst,
					     vpstate->fb_size);

		vop2_calc_drm_rect_for_splice(vpstate, &wsrc, &wdst, &right_wsrc, &right_wdst);
		splice_win = win->splice_win;
		vop2_win_atomic_update(splice_win, &right_wsrc, &right_wdst, pstate);
	} else {
		memcpy(&wsrc, &vpstate->src, sizeof(struct drm_rect));
		memcpy(&wdst, &vpstate->dest, sizeof(struct drm_rect));
		if (vop2_msmart_window(win)) {
			/*
			 * msmart multi-grid mode, get the totoal src rect and
			 * dst rect from msmart data. And the grid0's src rect
			 * and dst rect transferred by both drm plane and msmart
			 * data.
			 */
			if (vpstate->msmart_data && vpstate->msmart_data->data) {
				struct msmart_data *msmart_data = vpstate->msmart_data->data;

				wsrc.x1 = 0;
				wsrc.x2 = msmart_data->src_w;
				wsrc.y1 = 0;
				wsrc.y2 = msmart_data->src_h;
				wdst.x1 = msmart_data->crtc_x;
				wdst.x2 = msmart_data->crtc_x + msmart_data->crtc_w;
				wdst.y1 = msmart_data->crtc_y;
				wdst.y2 = msmart_data->crtc_y + msmart_data->crtc_h;
			}
		}
	}

	vop2_win_atomic_update(win, &wsrc, &wdst, pstate);
}

static const struct drm_plane_helper_funcs vop2_plane_helper_funcs = {
	.atomic_check = vop2_plane_atomic_check,
	.atomic_update = vop2_plane_atomic_update,
	.atomic_disable = vop2_plane_atomic_disable,
};

/**
 * rockchip_atomic_helper_update_plane - copy from drm_atomic_helper_update_plane
 * be designed to support async commit at ioctl DRM_IOCTL_MODE_SETPLANE.
 * @plane: plane object to update
 * @crtc: owning CRTC of owning plane
 * @fb: framebuffer to flip onto plane
 * @crtc_x: x offset of primary plane on crtc
 * @crtc_y: y offset of primary plane on crtc
 * @crtc_w: width of primary plane rectangle on crtc
 * @crtc_h: height of primary plane rectangle on crtc
 * @src_x: x offset of @fb for panning
 * @src_y: y offset of @fb for panning
 * @src_w: width of source rectangle in @fb
 * @src_h: height of source rectangle in @fb
 * @ctx: lock acquire context
 *
 * Provides a default plane update handler using the atomic driver interface.
 *
 * RETURNS:
 * Zero on success, error code on failure
 */
static int __maybe_unused
rockchip_atomic_helper_update_plane(struct drm_plane *plane,
				    struct drm_crtc *crtc,
				    struct drm_framebuffer *fb,
				    int crtc_x, int crtc_y,
				    unsigned int crtc_w, unsigned int crtc_h,
				    uint32_t src_x, uint32_t src_y,
				    uint32_t src_w, uint32_t src_h,
				    struct drm_modeset_acquire_ctx *ctx)
{
	struct drm_atomic_state *state;
	struct drm_plane_state *pstate;
	struct vop2_plane_state *vpstate;
	int ret = 0;

	state = drm_atomic_state_alloc(plane->dev);
	if (!state)
		return -ENOMEM;

	state->acquire_ctx = ctx;
	pstate = drm_atomic_get_plane_state(state, plane);
	if (IS_ERR(pstate)) {
		ret = PTR_ERR(pstate);
		goto fail;
	}

	vpstate = to_vop2_plane_state(pstate);

	ret = drm_atomic_set_crtc_for_plane(pstate, crtc);
	if (ret != 0)
		goto fail;
	drm_atomic_set_fb_for_plane(pstate, fb);
	pstate->crtc_x = crtc_x;
	pstate->crtc_y = crtc_y;
	pstate->crtc_w = crtc_w;
	pstate->crtc_h = crtc_h;
	pstate->src_x = src_x;
	pstate->src_y = src_y;
	pstate->src_w = src_w;
	pstate->src_h = src_h;

	if (plane == crtc->cursor || vpstate->async_commit)
		state->legacy_cursor_update = true;

	ret = drm_atomic_commit(state);
fail:
	drm_atomic_state_put(state);
	return ret;
}

/**
 * rockchip_atomic_helper_disable_plane - copy from drm_atomic_helper_disable_plane
 * be designed to support async commit at ioctl DRM_IOCTL_MODE_SETPLANE.
 *
 * @plane: plane to disable
 * @ctx: lock acquire context
 *
 * Provides a default plane disable handler using the atomic driver interface.
 *
 * RETURNS:
 * Zero on success, error code on failure
 */
static int __maybe_unused
rockchip_atomic_helper_disable_plane(struct drm_plane *plane,
				     struct drm_modeset_acquire_ctx *ctx)
{
	struct drm_atomic_state *state;
	struct drm_plane_state *pstate;
	struct vop2_plane_state *vpstate;
	int ret = 0;

	state = drm_atomic_state_alloc(plane->dev);
	if (!state)
		return -ENOMEM;

	state->acquire_ctx = ctx;
	pstate = drm_atomic_get_plane_state(state, plane);
	if (IS_ERR(pstate)) {
		ret = PTR_ERR(pstate);
		goto fail;
	}
	vpstate = to_vop2_plane_state(pstate);

	if ((pstate->crtc && pstate->crtc->cursor == plane) ||
	    vpstate->async_commit)
		pstate->state->legacy_cursor_update = true;

	ret = __drm_atomic_helper_disable_plane(plane, pstate);
	if (ret != 0)
		goto fail;

	ret = drm_atomic_commit(state);
fail:
	drm_atomic_state_put(state);
	return ret;
}

static void vop2_atomic_plane_reset(struct drm_plane *plane)
{
	struct vop2_plane_state *vpstate;
	struct vop2_win *win = to_vop2_win(plane);

	if (plane->state) {
		__drm_atomic_helper_plane_destroy_state(plane->state);
		vpstate = to_vop2_plane_state(plane->state);
		kfree(vpstate);
		plane->state = NULL;
	}

	vpstate = kzalloc(sizeof(*vpstate), GFP_KERNEL);
	if (!vpstate)
		return;

	__drm_atomic_helper_plane_reset(plane, &vpstate->base);
	vpstate->base.zpos = win->zpos;
	vpstate->alpha_map = 0x8000ff00;
	vpstate->base.color_encoding = DRM_COLOR_YCBCR_BT709;
	vpstate->base.color_range = DRM_COLOR_YCBCR_FULL_RANGE;
}

static struct drm_plane_state *vop2_atomic_plane_duplicate_state(struct drm_plane *plane)
{
	struct vop2_plane_state *old_vpstate;
	struct vop2_plane_state *vpstate;

	if (WARN_ON(!plane->state))
		return NULL;

	old_vpstate = to_vop2_plane_state(plane->state);
	vpstate = kmemdup(old_vpstate, sizeof(*vpstate), GFP_KERNEL);
	if (!vpstate)
		return NULL;

	vpstate->hdr_in = 0;
	vpstate->hdr2sdr_en = 0;

	if (vpstate->dci_data)
		drm_property_blob_get(vpstate->dci_data);
	if (vpstate->msmart_data)
		drm_property_blob_get(vpstate->msmart_data);
	if (vpstate->ext_data)
		drm_property_blob_get(vpstate->ext_data);

	__drm_atomic_helper_plane_duplicate_state(plane, &vpstate->base);

	return &vpstate->base;
}

static void vop2_atomic_plane_destroy_state(struct drm_plane *plane,
					    struct drm_plane_state *state)
{
	struct vop2_plane_state *vpstate = to_vop2_plane_state(state);

	drm_property_blob_put(vpstate->dci_data);
	drm_property_blob_put(vpstate->msmart_data);
	drm_property_blob_put(vpstate->ext_data);
	__drm_atomic_helper_plane_destroy_state(state);

	kfree(vpstate);
}

/* copied from drm_atomic.c */
static int
vop2_atomic_replace_property_blob_from_id(struct drm_device *dev,
					 struct drm_property_blob **blob,
					 uint64_t blob_id,
					 ssize_t expected_size,
					 ssize_t expected_elem_size,
					 bool *replaced)
{
	struct drm_property_blob *new_blob = NULL;

	if (blob_id != 0) {
		new_blob = drm_property_lookup_blob(dev, blob_id);
		if (new_blob == NULL)
			return -EINVAL;

		if (expected_size > 0 &&
		    new_blob->length != expected_size) {
			drm_property_blob_put(new_blob);
			return -EINVAL;
		}
		if (expected_elem_size > 0 && new_blob->length % expected_elem_size != 0) {
			drm_property_blob_put(new_blob);
			return -EINVAL;
		}
	}

	*replaced |= drm_property_replace_blob(blob, new_blob);
	drm_property_blob_put(new_blob);

	return 0;
}

static int vop2_atomic_plane_set_property(struct drm_plane *plane,
					  struct drm_plane_state *state,
					  struct drm_property *property,
					  uint64_t val)
{
	struct drm_device *drm_dev = plane->dev;
	struct rockchip_drm_private *private = plane->dev->dev_private;
	struct vop2_plane_state *vpstate = to_vop2_plane_state(state);
	struct vop2_win *win = to_vop2_win(plane);
	int ret;
	bool replaced = false;

	if (property == private->eotf_prop) {
		vpstate->eotf = val;
		return 0;
	}

	if (property == private->async_commit_prop) {
		vpstate->async_commit = val;
		return 0;
	}

	if (property == private->bg_prop) {
		vpstate->background = val;
		return 0;
	}

	if (property == win->color_key_prop) {
		vpstate->color_key = val;
		return 0;
	}

	if (property == win->alpha_map_prop) {
		vpstate->alpha_map = val;
		return 0;
	}

	if (property == win->dci_data_prop) {
		ret = vop2_atomic_replace_property_blob_from_id(drm_dev,
								&vpstate->dci_data,
								val,
								sizeof(struct dci_data), -1,
								&replaced);
		return ret;
	}

	if (property == win->msmart_data_prop) {
		ret = vop2_atomic_replace_property_blob_from_id(drm_dev,
								&vpstate->msmart_data,
								val,
								sizeof(struct msmart_data), -1,
								&replaced);
		return ret;
	}

	if (property == win->rk_plane_extend_data_prop) {
		ret = vop2_atomic_replace_property_blob_from_id(drm_dev, &vpstate->ext_data, val,
								-1, -1, &replaced);
		return ret;
	}

	if (property == private->dovi_input_type_prop) {
		vpstate->dovi_input_type = val;
		return 0;
	}

	DRM_ERROR("failed to set vop2 plane property id:%d, name:%s\n",
		  property->base.id, property->name);

	return -EINVAL;
}

static int vop2_atomic_plane_get_property(struct drm_plane *plane,
					  const struct drm_plane_state *state,
					  struct drm_property *property,
					  uint64_t *val)
{
	struct rockchip_drm_private *private = plane->dev->dev_private;
	struct vop2_plane_state *vpstate = to_vop2_plane_state(state);
	struct vop2_win *win = to_vop2_win(plane);

	if (property == private->eotf_prop) {
		*val = vpstate->eotf;
		return 0;
	}

	if (property == private->async_commit_prop) {
		*val = vpstate->async_commit;
		return 0;
	}

	if (property == private->share_id_prop) {
		int i;
		struct drm_mode_object *obj = &plane->base;

		for (i = 0; i < obj->properties->count; i++) {
			if (obj->properties->properties[i] == property) {
				*val = obj->properties->values[i];
				return 0;
			}
		}
	}

	if (property == private->bg_prop) {
		*val = vpstate->background;
		return 0;
	}

	if (property == win->color_key_prop) {
		*val = vpstate->color_key;
		return 0;
	}

	if (property == win->alpha_map_prop) {
		*val = vpstate->alpha_map;
		return 0;
	}

	if (property == win->dci_data_prop) {
		*val = vpstate->dci_data ? vpstate->dci_data->base.id : 0;
		return 0;
	}

	if (property == win->msmart_data_prop) {
		*val = vpstate->msmart_data ? vpstate->msmart_data->base.id : 0;
		return 0;
	}

	if (property == win->rk_plane_extend_data_prop) {
		*val = vpstate->ext_data ? vpstate->ext_data->base.id : 0;
		return 0;
	}

	if (property == private->dovi_input_type_prop) {
		*val = vpstate->dovi_input_type;
		return 0;
	}

	DRM_ERROR("failed to get vop2 plane property id:%d, name:%s\n",
		  property->base.id, property->name);

	return -EINVAL;
}

static const struct drm_plane_funcs vop2_plane_funcs = {
	.update_plane	= rockchip_atomic_helper_update_plane,
	.disable_plane	= rockchip_atomic_helper_disable_plane,
	.destroy = drm_plane_cleanup,
	.reset = vop2_atomic_plane_reset,
	.atomic_duplicate_state = vop2_atomic_plane_duplicate_state,
	.atomic_destroy_state = vop2_atomic_plane_destroy_state,
	.atomic_set_property = vop2_atomic_plane_set_property,
	.atomic_get_property = vop2_atomic_plane_get_property,
	.format_mod_supported = rockchip_vop2_mod_supported,
};

static int vop2_crtc_enable_vblank(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	const struct vop_intr *intr = vp_data->intr;
	unsigned long flags;

	if (WARN_ON(!vop2->is_enabled))
		return -EPERM;

	spin_lock_irqsave(&vop2->irq_lock, flags);

	VOP_INTR_SET_TYPE(vop2, intr, clear, FS_FIELD_INTR, 1);
	VOP_INTR_SET_TYPE(vop2, intr, enable, FS_FIELD_INTR, 1);

	spin_unlock_irqrestore(&vop2->irq_lock, flags);

	return 0;
}

static void vop2_crtc_disable_vblank(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	const struct vop_intr *intr = vp_data->intr;
	unsigned long flags;

	if (WARN_ON(!vop2->is_enabled))
		return;

	spin_lock_irqsave(&vop2->irq_lock, flags);

	VOP_INTR_SET_TYPE(vop2, intr, enable, FS_FIELD_INTR, 0);

	spin_unlock_irqrestore(&vop2->irq_lock, flags);
}

static void vop2_crtc_cancel_pending_vblank(struct drm_crtc *crtc,
					    struct drm_file *file_priv)
{
	struct drm_device *drm = crtc->dev;
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct drm_pending_vblank_event *e;
	unsigned long flags;

	spin_lock_irqsave(&drm->event_lock, flags);
	e = vp->event;
	if (e && e->base.file_priv == file_priv) {
		vp->event = NULL;

		//e->base.destroy(&e->base);//todo
		file_priv->event_space += sizeof(e->event);
	}
	spin_unlock_irqrestore(&drm->event_lock, flags);
}

static bool vop2_crtc_line_flag_irq_is_enabled(struct vop2_video_port *vp)
{
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	const struct vop_intr *intr = vp_data->intr;
	uint32_t line_flag_irq;
	unsigned long flags;

	spin_lock_irqsave(&vop2->irq_lock, flags);
	line_flag_irq = VOP_INTR_GET_TYPE(vop2, intr, enable, LINE_FLAG_INTR);
	spin_unlock_irqrestore(&vop2->irq_lock, flags);

	return !!line_flag_irq;
}

static void vop2_crtc_line_flag_irq_enable(struct vop2_video_port *vp)
{
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	const struct vop_intr *intr = vp_data->intr;
	unsigned long flags;

	if (!vop2->is_enabled)
		return;

	spin_lock_irqsave(&vop2->irq_lock, flags);
	VOP_INTR_SET_TYPE(vop2, intr, clear, LINE_FLAG_INTR, 1);
	VOP_INTR_SET_TYPE(vop2, intr, enable, LINE_FLAG_INTR, 1);
	spin_unlock_irqrestore(&vop2->irq_lock, flags);
}

static void vop2_crtc_line_flag_irq_disable(struct vop2_video_port *vp)
{
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	const struct vop_intr *intr = vp_data->intr;
	unsigned long flags;

	if (!vop2->is_enabled)
		return;

	spin_lock_irqsave(&vop2->irq_lock, flags);
	VOP_INTR_SET_TYPE(vop2, intr, enable, LINE_FLAG_INTR, 0);
	spin_unlock_irqrestore(&vop2->irq_lock, flags);
}

static void vop3_mcu_mode_setup(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;

	VOP_MODULE_SET(vop2, vp, mcu_type, 1);
	VOP_MODULE_SET(vop2, vp, mcu_hold_mode, 1);
	VOP_MODULE_SET(vop2, vp, mcu_pix_total, vp->mcu_timing.mcu_pix_total);
	VOP_MODULE_SET(vop2, vp, mcu_cs_pst, vp->mcu_timing.mcu_cs_pst);
	VOP_MODULE_SET(vop2, vp, mcu_cs_pend, vp->mcu_timing.mcu_cs_pend);
	VOP_MODULE_SET(vop2, vp, mcu_rw_pst, vp->mcu_timing.mcu_rw_pst);
	VOP_MODULE_SET(vop2, vp, mcu_rw_pend, vp->mcu_timing.mcu_rw_pend);
}

static void vop3_mcu_bypass_mode_setup(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;

	VOP_MODULE_SET(vop2, vp, mcu_type, 1);
	VOP_MODULE_SET(vop2, vp, mcu_hold_mode, 1);
	VOP_MODULE_SET(vop2, vp, mcu_pix_total, 53);
	VOP_MODULE_SET(vop2, vp, mcu_cs_pst, 6);
	VOP_MODULE_SET(vop2, vp, mcu_cs_pend, 48);
	VOP_MODULE_SET(vop2, vp, mcu_rw_pst, 12);
	VOP_MODULE_SET(vop2, vp, mcu_rw_pend, 30);
}

static u32 vop3_mode_done(struct vop2_video_port *vp)
{
	return VOP_MODULE_GET(vp->vop2, vp, out_mode);
}

static void vop3_set_out_mode(struct drm_crtc *crtc, u32 out_mode)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	int ret;
	u32 val;

	VOP_MODULE_SET(vop2, vp, out_mode, out_mode);
	vop2_cfg_done(crtc);
	ret = readx_poll_timeout(vop3_mode_done, vp, val, val == out_mode,
				 1000, 500 * 1000);
	if (ret)
		dev_err(vop2->dev, "wait mode 0x%x timeout\n", out_mode);
}

static void vop3_crtc_send_mcu_cmd(struct drm_crtc *crtc, u32 type, u32 value)
{
	struct drm_crtc_state *crtc_state;
	struct drm_display_mode *adjusted_mode;
	struct vop2_video_port *vp;
	struct vop2 *vop2;

	if (!crtc)
		return;

	crtc_state = crtc->state;
	adjusted_mode = &crtc_state->adjusted_mode;
	vp = to_vop2_video_port(crtc);
	vop2 = vp->vop2;

	/*
	 * 1.set mcu bypass mode timing.
	 * 2.set dclk rate to 150M.
	 */
	if ((type == MCU_SETBYPASS) && value) {
		vop3_mcu_bypass_mode_setup(crtc);
		clk_set_rate(vp->dclk, 150000000);
	}

	mutex_lock(&vop2->vop2_lock);
	if (vop2 && vop2->is_enabled) {
		switch (type) {
		case MCU_WRCMD:
			VOP_MODULE_SET(vop2, vp, mcu_rs, 0);
			VOP_MODULE_SET(vop2, vp, mcu_rw_bypass_port, value);
			VOP_MODULE_SET(vop2, vp, mcu_rs, 1);
			break;
		case MCU_WRDATA:
			VOP_MODULE_SET(vop2, vp, mcu_rs, 1);
			VOP_MODULE_SET(vop2, vp, mcu_rw_bypass_port, value);
			break;
		case MCU_SETBYPASS:
			VOP_MODULE_SET(vop2, vp, mcu_bypass, value ? 1 : 0);
			break;
		default:
			break;
		}
	}
	mutex_unlock(&vop2->vop2_lock);

	/*
	 * 1.restore mcu data mode timing.
	 * 2.restore dclk rate to crtc_clock.
	 */
	if ((type == MCU_SETBYPASS) && !value) {
		vop3_mcu_mode_setup(crtc);
		clk_set_rate(vp->dclk, adjusted_mode->crtc_clock * 1000);
	}
}

static int vop2_crtc_wait_vact_end(struct drm_crtc *crtc, unsigned int mstimeout)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	unsigned long jiffies_left;
	int ret = 0;

	if (!vop2->is_enabled)
		return -ENODEV;

	mutex_lock(&vop2->vop2_lock);

	if (vop2_crtc_line_flag_irq_is_enabled(vp)) {
		ret = -EBUSY;
		goto out;
	}

	reinit_completion(&vp->line_flag_completion);
	vop2_crtc_line_flag_irq_enable(vp);
	jiffies_left = wait_for_completion_timeout(&vp->line_flag_completion,
						   msecs_to_jiffies(mstimeout));
	vop2_crtc_line_flag_irq_disable(vp);

	if (jiffies_left == 0) {
		DRM_DEV_ERROR(vop2->dev, "timeout waiting for lineflag IRQ\n");
		ret = -ETIMEDOUT;
		goto out;
	}

out:
	mutex_unlock(&vop2->vop2_lock);
	return ret;
}

static int vop2_crtc_enable_line_flag_event(struct drm_crtc *crtc, uint32_t line)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	const struct vop_intr *intr = vp_data->intr;
	unsigned long flags;

	if (WARN_ON(!vop2->is_enabled))
		return -EPERM;

	spin_lock_irqsave(&vop2->irq_lock, flags);

	VOP_INTR_SET(vop2, intr, line_flag_num[1], line);

	VOP_INTR_SET_TYPE(vop2, intr, clear, LINE_FLAG1_INTR, 1);
	VOP_INTR_SET_TYPE(vop2, intr, enable, LINE_FLAG1_INTR, 1);

	spin_unlock_irqrestore(&vop2->irq_lock, flags);

	return 0;
}

static void vop2_crtc_disable_line_flag_event(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	const struct vop_intr *intr = vp_data->intr;
	unsigned long flags;

	if (WARN_ON(!vop2->is_enabled))
		return;

	spin_lock_irqsave(&vop2->irq_lock, flags);

	VOP_INTR_SET_TYPE(vop2, intr, enable, LINE_FLAG1_INTR, 0);

	spin_unlock_irqrestore(&vop2->irq_lock, flags);
}

static int vop2_crtc_get_initial_acm_info(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct post_acm *acm = &vp->acm_info;
	s16 *lut_y;
	s16 *lut_h;
	s16 *lut_s;
	u32 value;
	int i;

	value = readl(vop2->acm_res.regs + RK3528_ACM_CTRL);
	acm->acm_enable = value & 0x1;
	value = readl(vop2->acm_res.regs + RK3528_ACM_DELTA_RANGE);
	acm->y_gain = value & 0x3ff;
	acm->h_gain = (value >> 10) & 0x3ff;
	acm->s_gain = (value >> 20) & 0x3ff;

	lut_y = &acm->gain_lut_hy[0];
	lut_h = &acm->gain_lut_hy[ACM_GAIN_LUT_HY_LENGTH];
	lut_s = &acm->gain_lut_hy[ACM_GAIN_LUT_HY_LENGTH * 2];
	for (i = 0; i < ACM_GAIN_LUT_HY_LENGTH; i++) {
		value = readl(vop2->acm_res.regs + RK3528_ACM_YHS_DEL_HY_SEG0 + (i << 2));
		lut_y[i] = value & 0xff;
		lut_h[i] = (value >> 8) & 0xff;
		lut_s[i] = (value >> 16) & 0xff;
	}

	lut_y = &acm->gain_lut_hs[0];
	lut_h = &acm->gain_lut_hs[ACM_GAIN_LUT_HS_LENGTH];
	lut_s = &acm->gain_lut_hs[ACM_GAIN_LUT_HS_LENGTH * 2];
	for (i = 0; i < ACM_GAIN_LUT_HS_LENGTH; i++) {
		value = readl(vop2->acm_res.regs + RK3528_ACM_YHS_DEL_HS_SEG0 + (i << 2));
		lut_y[i] = value & 0xff;
		lut_h[i] = (value >> 8) & 0xff;
		lut_s[i] = (value >> 16) & 0xff;
	}

	lut_y = &acm->delta_lut_h[0];
	lut_h = &acm->delta_lut_h[ACM_DELTA_LUT_H_LENGTH];
	lut_s = &acm->delta_lut_h[ACM_DELTA_LUT_H_LENGTH * 2];
	for (i = 0; i < ACM_DELTA_LUT_H_LENGTH; i++) {
		value = readl(vop2->acm_res.regs + RK3528_ACM_YHS_DEL_HGAIN_SEG0 + (i << 2));
		lut_y[i] = value & 0x3ff;
		lut_h[i] = (value >> 12) & 0xff;
		lut_s[i] = (value >> 20) & 0x3ff;
	}

	return 0;
}

static void vop2_crtc_get_initial_sharp_info(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct drm_crtc_state *crtc_state;
	struct drm_property_blob *blob;
	struct rockchip_crtc_state *vcstate;
	struct post_sharp post_sharp = {};
	u32 *regs;
	u32 sharp_regs_len;
	int i;

	if (!vop2->sharp_res.regs || !(readl(vop2->sharp_res.regs) & BIT(0)))
		return;

	crtc_state = drm_atomic_get_crtc_state(crtc->state->state, crtc);
	if (IS_ERR_OR_NULL(crtc_state))
		return;
	vcstate = to_rockchip_crtc_state(crtc_state);

	post_sharp.plat = vop2->version;
	if (post_sharp.plat == VOP_VERSION_RK3576 || post_sharp.plat == VOP_VERSION_RK3538) {
		sharp_regs_len = ARRAY_SIZE(post_sharp.regs_v1.regs);
		regs = post_sharp.regs_v1.regs;
	} else {
		sharp_regs_len = ARRAY_SIZE(post_sharp.regs_v2.regs);
		regs = post_sharp.regs_v2.regs;
	}

	for (i = 0; i < sharp_regs_len; i++)
		regs[i] = readl(vop2->sharp_res.regs + i * 4);

	blob = drm_property_create_blob(vop2->drm_dev, sizeof(struct post_sharp), &post_sharp);
	if (IS_ERR_OR_NULL(blob)) {
		dev_err(vop2->dev, "failed to create post sharp blob for vp%d\n", vp->id);
		return;
	}
	drm_property_blob_put(vcstate->post_sharp_data);
	vcstate->post_sharp_data = blob;
}

static int vop2_crtc_loader_protect(struct drm_crtc *crtc, bool on, void *data)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct rockchip_crtc_state *vcstate;
	struct vop2 *vop2 = vp->vop2;
	struct rockchip_drm_private *private = crtc->dev->dev_private;
	const struct vop2_video_port_data *vp_data = &vop2->data->vp[vp->id];
	struct vop2_video_port *splice_vp = &vop2->vps[vp_data->splice_vp_id];
	struct drm_crtc_state *crtc_state;
	struct drm_display_mode *mode;
	struct vop2_win *win, *splice_win;
	struct vop2_extend_pll *ext_pll;
	struct clk *parent_clk;
	const char *clk_name;
	struct vop2_power_domain *pd;

	if (on == vp->loader_protect)
		return 0;

	if (on) {
		vp->loader_protect = true;
		vop2->active_vp_mask |= BIT(vp->id);
		vop2->active_display_mask |= BIT(vp->id);
		vop2_set_system_status(vop2, true);
		vop2_initial(crtc);
		if (crtc->primary) {
			win = to_vop2_win(crtc->primary);
			if (VOP_WIN_GET(vop2, win, enable)) {
				/* set enable in regbaks */
				VOP_WIN_SET(vop2, win, enable, 1);
				pd = win->pd;
				while (pd) {
					pd->ref_count++;
					pd->vp_mask |= BIT(vp->id);
					pd = pd->parent;
				}
				if (!vop2_sub_window(win))
					vp->enabled_win_mask |= BIT(win->phys_id);
				crtc_state = drm_atomic_get_crtc_state(crtc->state->state, crtc);
				vcstate = to_rockchip_crtc_state(crtc_state);
				vp->output_if = vcstate->output_if;
				mode = &crtc_state->adjusted_mode;
				if (mode->hdisplay > VOP2_MAX_VP_OUTPUT_WIDTH)	{
					vcstate->splice_mode = true;
					splice_win = vop2_find_win_by_phys_id(vop2,
									      win->splice_win_id);
					splice_win->splice_mode_right = true;
					splice_win->left_win = win;
					win->splice_win = splice_win;
					splice_vp->win_mask |=  BIT(splice_win->phys_id);
					splice_win->vp_mask = BIT(splice_vp->id);
					vop2->active_vp_mask |= BIT(splice_vp->id);
					if (!vop2_sub_window(splice_win))
						vp->enabled_win_mask |= BIT(splice_win->phys_id);

					if (splice_win->pd &&
					    VOP_WIN_GET(vop2, splice_win, enable)) {
						/* set enable in regbaks */
						VOP_WIN_SET(vop2, splice_win, enable, 1);
						pd = splice_win->pd;
						while (pd) {
							pd->ref_count++;
							pd->vp_mask |= BIT(splice_vp->id);
							pd = pd->parent;
						}
					}
				}
			}
		}
		parent_clk = clk_get_parent(vp->dclk);
		clk_name = __clk_get_name(parent_clk);
		if (!strcmp(clk_name, "clk_hdmiphy_pixel0")) {
			ext_pll = vop2_extend_clk_find_by_name(vop2, "hdmi0_phy_pll");
			if (ext_pll)
				ext_pll->vp_mask |= BIT(vp->id);
		} else if (!strcmp(clk_name, "clk_hdmiphy_pixel1")) {
			ext_pll = vop2_extend_clk_find_by_name(vop2, "hdmi1_phy_pll");
			if (ext_pll)
				ext_pll->vp_mask |= BIT(vp->id);
		}
		drm_crtc_vblank_on(crtc);
		if (is_vop3(vop2)) {
			/*
			 * According to IC design, ACM and MCU display interfaces are
			 * mutually exclusive. When the MCU display interface is enabled,
			 * the ACM configuration must not be initialized during the loader
			 * protect.
			 *
			 * Otherwise, once ACM is enabled, the output of the MCU sync and
			 * data pins will be stuck high, which will cause the MCU panel
			 * to fail to initialize and display properly.
			 */
			if ((vp_data->feature & VOP_FEATURE_POST_ACM) &&
			    !vp->mcu_timing.mcu_pix_total)
				vop2_crtc_get_initial_acm_info(crtc);
			if (data && (vp_data->feature & VOP_FEATURE_POST_CSC))
				memcpy(&vp->csc_info, data, sizeof(struct post_csc));
			if (vp_data->feature & VOP_FEATURE_POST_SHARP)
				vop2_crtc_get_initial_sharp_info(crtc);
		}
		if (private->cubic_lut[vp->id].enable) {
			dma_addr_t cubic_lut_mst;
			struct loader_cubic_lut *cubic_lut = &private->cubic_lut[vp->id];

			cubic_lut_mst = cubic_lut->offset + private->cubic_lut_dma_addr;
			VOP_MODULE_SET64(vop2, vp, cubic_lut_mst, cubic_lut_mst);
		}
	} else {
		vop2_crtc_atomic_disable(crtc, crtc->state->state);
	}

	return 0;
}

static const char *hdr_to_string(enum vop_hdr_format hdr_format)
{
	switch (hdr_format) {
	case HDR_HDR10:
		return "HDR10";
	case HDR_HLGSTATIC:
		return "HLG";
	case HDR_HDR10PLUS:
		return "HDR10PLUS";
	case HDR_HDRVIVID:
		return "HDRVIVID";
	case HDR_DOVI:
		return "DOVI";
	default:
		return "SDR";
	}
}

static const char *csc_legacy_mode_to_string(int csc_mode)
{
	switch (csc_mode) {
	case CSC_BT601L:
		return "BT.601_L";
	case CSC_BT601F:
		return "BT.601_F";
	case CSC_BT709L:
	case CSC_BT709L_13BIT:
		return "BT.709_L";
	case CSC_BT709F_13BIT:
		return "BT.709_F";
	case CSC_BT2020L:
	case CSC_BT2020L_13BIT:
		return "BT.2020_L";
	case CSC_BT2020F_13BIT:
		return "BT.2020_F";
	default:
		return "Unknown";
	}
}

static const char *csc_mode_to_string(struct vop2 *vop2, int csc_mode)
{
	if (vop2->version >= VOP_VERSION_RK3572)
		return rockchip_full_func_csc_get_mode_name(csc_mode);

	return csc_legacy_mode_to_string(csc_mode);
}

#define DEBUG_PRINT(args...) \
		do { \
			if (s) \
				seq_printf(s, args); \
			else \
				pr_err(args); \
		} while (0)

static void vop3_msmart_info_dump(struct seq_file *s, struct drm_plane *plane)
{
	struct vop2_win *win = to_vop2_win(plane);
	struct drm_plane_state *pstate = plane->state;
	struct vop2_plane_state *vpstate = to_vop2_plane_state(pstate);
	struct msmart_data *msmart_data;
	struct rockchip_vop_msmart_grid *grid;
	int i;

	if (!vop2_msmart_window(win))
		return;

	if (!vpstate->msmart_data || !vpstate->msmart_data->data)
		return;

	msmart_data = (struct msmart_data *)vpstate->msmart_data->data;
	DEBUG_PRINT("\tgrid total src: pos[0, 0] rect[%d x %d]\n",
		    msmart_data->src_w >> 16, msmart_data->src_h >> 16);
	DEBUG_PRINT("\tgrid total crtc: pos[%d, %d] rect[%d x %d]\n",
		    msmart_data->crtc_x, msmart_data->crtc_y,
		    msmart_data->crtc_w, msmart_data->crtc_h);
	for (i = 0; i < msmart_data->active_grid_num; i++) {
		grid = &msmart_data->grid[i];
		DEBUG_PRINT("\tgrid%d src: pos[%d, %d] rect[%d x %d]\n", i,
			    grid->src_x >> 16, grid->src_y >> 16,
			    grid->src_w >> 16, grid->src_h >> 16);
		DEBUG_PRINT("\tgrid%d dst: pos[%d, %d] rect[%d x %d]\n", i,
			    grid->dst_x, grid->dst_y,
			    grid->dst_w, grid->dst_h);
	}
}

static int vop2_plane_info_dump(struct seq_file *s, struct drm_plane *plane)
{
	struct vop2_win *win = to_vop2_win(plane);
	struct vop2 *vop2 = win->vop2;
	struct drm_plane_state *pstate = plane->state;
	struct vop2_plane_state *vpstate = to_vop2_plane_state(pstate);
	struct drm_rect *src, *dest;
	struct drm_framebuffer *fb = pstate->fb;
	struct drm_gem_object *obj;
	struct rockchip_gem_object *rk_obj;
	dma_addr_t fb_addr;

	int i;

	DEBUG_PRINT("    %s: %s\n", win->name, pstate->crtc ? "ACTIVE" : "DISABLED");
	if (!fb)
		return 0;

	src = &vpstate->src;
	dest = &vpstate->dest;

	DEBUG_PRINT("\twin_id: %d\n", win->win_id);

	DEBUG_PRINT("\tformat: %p4cc%s pixel_blend_mode[%d] glb_alpha[0x%x]\n",
		    &fb->format->format, rockchip_drm_modifier_to_string(fb->modifier),
		    pstate->pixel_blend_mode, vpstate->global_alpha);
	DEBUG_PRINT("\tcolor: hdr_type[%s] eotf[%d] color-encoding[%s] color-range[%s]\n",
		    hdr_to_string(vpstate->hdr_type), vpstate->eotf,
		    rockchip_drm_get_color_encoding_name(pstate->color_encoding),
		    rockchip_drm_get_color_range_name(pstate->color_range));
	DEBUG_PRINT("\trotate: xmirror: %d ymirror: %d rotate_90: %d rotate_270: %d\n",
		    vpstate->xmirror_en, vpstate->ymirror_en, vpstate->rotate_90_en,
		    vpstate->rotate_270_en);
	DEBUG_PRINT("\tcsc: y2r[%s] r2y[%s] dci[%d] cgc[%d] hdr2sdr[%d]\n",
		    vpstate->y2r_en ? csc_mode_to_string(vop2, vpstate->csc_mode) : "off",
		    vpstate->r2y_en ? csc_mode_to_string(vop2, vpstate->csc_mode) : "off",
		    vpstate->dci_en, vpstate->cgc_en, vpstate->hdr2sdr_en);
	DEBUG_PRINT("\tzpos: %d\n", vpstate->zpos);
	DEBUG_PRINT("\tsrc: pos[%d, %d] rect[%d x %d]\n", src->x1 >> 16,
		    src->y1 >> 16, drm_rect_width(src) >> 16,
		    drm_rect_height(src) >> 16);
	DEBUG_PRINT("\tdst: pos[%d, %d] rect[%d x %d]\n", dest->x1, dest->y1,
		    drm_rect_width(dest), drm_rect_height(dest));

	for (i = 0; i < fb->format->num_planes; i++) {
		obj = fb->obj[0];
		rk_obj = to_rockchip_obj(obj);
		fb_addr = rk_obj->dma_addr + fb->offsets[0];

		DEBUG_PRINT("\tbuf[%d]: addr: %pad pitch: %d offset: %d\n",
			    i, &fb_addr, fb->pitches[i], fb->offsets[i]);
	}

	vop3_msmart_info_dump(s, plane);

	return 0;
}

static void vop2_dump_connector_on_crtc(struct drm_crtc *crtc, struct seq_file *s)
{
	struct drm_connector_list_iter conn_iter;
	struct drm_connector *connector;

	drm_connector_list_iter_begin(crtc->dev, &conn_iter);
	drm_for_each_connector_iter(connector, &conn_iter) {
		if (crtc->state->connector_mask & drm_connector_mask(connector))
			DEBUG_PRINT("    Connector:%s\tEncoder: %s\n",
				    connector->name, connector->encoder->name);

	}
	drm_connector_list_iter_end(&conn_iter);
}

static int vop2_vrr_info_dump(struct drm_crtc *crtc, struct seq_file *s)
{
	struct drm_display_mode *mode = &crtc->state->adjusted_mode;
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	int current_pixel_clock;
	int current_htotal, current_hfp;
	int current_vtotal, current_vfp;

	if (!vcstate->min_refresh_rate || !vcstate->max_refresh_rate)
		return 0;

	DEBUG_PRINT("    Variable refresh rate info:\n");
	DEBUG_PRINT("\tMin refresh rate: %d\n", vcstate->min_refresh_rate);
	DEBUG_PRINT("\tMax refresh rate: %d\n", vcstate->max_refresh_rate);

	if (vcstate->request_refresh_rate < vcstate->min_refresh_rate ||
	    vcstate->request_refresh_rate > vcstate->max_refresh_rate) {
		DEBUG_PRINT("\tInvalid request rate:%d\n", vcstate->request_refresh_rate);
		return -EINVAL;
	}

	DEBUG_PRINT("\tCurrent refresh rate: %d\n", vcstate->request_refresh_rate);

	switch (vcstate->vrr_mode) {
	case ROCKCHIP_VRR_DCLK_MODE:
		DEBUG_PRINT("\tType: DCLK\n");
		current_pixel_clock = mode->crtc_clock * vcstate->request_refresh_rate /
				      drm_mode_vrefresh(mode);
		DEBUG_PRINT("\tCurrent pixel clock:%d\n", current_pixel_clock);
		break;
	case ROCKCHIP_VRR_HFP_MODE:
		DEBUG_PRINT("\tType: HFP\n");
		current_htotal = mode->htotal * drm_mode_vrefresh(mode) /
				 vcstate->request_refresh_rate;
		current_hfp = mode->hsync_start - mode->hdisplay + current_htotal - mode->htotal;
		DEBUG_PRINT("\tCurrent hfp:%d\n", current_hfp);
		break;
	case ROCKCHIP_VRR_VFP_MODE:
		DEBUG_PRINT("\tType: VFP\n");
		current_vtotal = mode->vtotal * drm_mode_vrefresh(mode) /
				 vcstate->request_refresh_rate;
		current_vfp = mode->vsync_start - mode->vdisplay + current_vtotal - mode->vtotal;
		DEBUG_PRINT("\tCurrent vfp:%d\n", current_vfp);
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static int vop2_crtc_debugfs_dump(struct drm_crtc *crtc, struct seq_file *s)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct drm_crtc_state *crtc_state = crtc->state;
	struct drm_display_mode *mode = &crtc->state->adjusted_mode;
	struct drm_display_mode tmp;
	struct rockchip_crtc_state *state = to_rockchip_crtc_state(crtc->state);
	bool interlaced = !!(mode->flags & DRM_MODE_FLAG_INTERLACE);
	struct drm_plane *plane;
	unsigned long aclk_rate;
	u64 dividend, dclk_rate_kHz;
	u32 actual_fps_x100;

	DEBUG_PRINT("Video Port%d: %s\n", vp->id, crtc_state->active ? "ACTIVE" : "DISABLED");

	if (!crtc_state->active)
		return 0;

	/*
	 * clk_get_rate can't run in interrupt context,
	 * for example, called from iommu fault handler
	 */
	if (!s)
		aclk_rate = vop2->aclk_current_freq;
	else
		aclk_rate = clk_get_rate(vop2->aclk);

	/* Calculate refresh rate multiplied by 100 to keep two decimal precision */
	drm_mode_copy(&tmp, mode);
	tmp.clock *= 100;
	dclk_rate_kHz = clk_get_rate(vp->dclk) / 1000;
	/* The expected crtc_clock and actual hardware dclk may have integer multiple relation */
	dclk_rate_kHz *= DIV64_U64_ROUND_CLOSEST((u64)mode->crtc_clock, dclk_rate_kHz);
	dividend = mul_u32_u32(drm_mode_vrefresh(&tmp), dclk_rate_kHz);
	actual_fps_x100 = div64_u64(dividend, (u64)mode->crtc_clock);

	vop2_dump_connector_on_crtc(crtc, s);
	DEBUG_PRINT("\tbus_format[%x]: %s\n", state->bus_format,
		    drm_get_bus_format_name(state->bus_format));
	DEBUG_PRINT("\toverlay_mode[%s] output_mode[%x] ",
		    state->yuv_overlay ? "YUV" : "RGB", state->output_mode);
	DEBUG_PRINT("hdr_type[%s] eotf[%d] color-encoding[%s] color-range[%s]\n",
		    hdr_to_string(state->hdr_type), state->eotf,
		    rockchip_drm_get_color_encoding_name(state->color_encoding),
		    rockchip_drm_get_color_range_name(state->color_range));
	DEBUG_PRINT("\tr2y[%s] sharp[%d] acm[%d] y2r[%s]\n",
		    state->post_r2y_en ? csc_mode_to_string(vop2, state->post_csc_mode) : "off",
		    state->sharp_en, state->acm_en, state->post_y2r_en ?
		    csc_mode_to_string(vop2, state->post_csc_y2r_mode) : "off");
	DEBUG_PRINT("    Display mode: %dx%d%s%u.%02u\n",
		    mode->hdisplay, mode->vdisplay, interlaced ? "i" : "p",
		    actual_fps_x100 / 100, actual_fps_x100 % 100);
	DEBUG_PRINT("\tdclk[%d kHz] crtc_dclk[%d kHz] real_dclk[%lu kHz] aclk[%ld kHz] type[%x] flag[%x]\n",
		    mode->clock, mode->crtc_clock, clk_get_rate(vp->dclk) / 1000, aclk_rate / 1000,
		    mode->type, mode->flags);
	DEBUG_PRINT("\tH: %d %d %d %d\n", mode->hdisplay, mode->hsync_start,
		    mode->hsync_end, mode->htotal);
	DEBUG_PRINT("\tV: %d %d %d %d\n", mode->vdisplay, mode->vsync_start,
		    mode->vsync_end, mode->vtotal);
	DEBUG_PRINT("\tFixed H: %d %d %d %d\n", mode->crtc_hdisplay, mode->crtc_hsync_start,
		    mode->crtc_hsync_end, mode->crtc_htotal);
	DEBUG_PRINT("\tFixed V: %d %d %d %d\n", mode->crtc_vdisplay, mode->crtc_vsync_start,
		    mode->crtc_vsync_end, mode->crtc_vtotal);

	vop2_vrr_info_dump(crtc, s);

	drm_atomic_crtc_for_each_plane(plane, crtc) {
		vop2_plane_info_dump(s, plane);
	}

	return 0;
}

static struct vop2_resource *vop2_get_resource(struct vop2 *vop2,
					       const struct vop_dump_regs *regs)
{
	if (!strcmp(regs->name, "ACM"))
		return &vop2->acm_res;

	if (!strcmp(regs->name, "SHARP"))
		return &vop2->sharp_res;

	return &vop2->base_res;
}

static void vop2_crtc_regs_dump(struct drm_crtc *crtc, struct seq_file *s)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	struct drm_crtc_state *cstate = crtc->state;
	const struct vop_dump_regs *regs = vop2->data->dump_regs;
	uint32_t len = 128;
	unsigned int n, i, j;
	resource_size_t offset_addr;
	uint32_t offset;
	struct drm_crtc *first_active_crtc = NULL;
	struct vop2_resource *res;

	if (!cstate->active)
		return;

	/* only need to dump once at first active crtc for vop2 */
	for (i = 0; i < vop2_data->nr_vps; i++) {
		if (vop2->vps[i].rockchip_crtc.crtc.state &&
		    vop2->vps[i].rockchip_crtc.crtc.state->active) {
			first_active_crtc = &vop2->vps[i].rockchip_crtc.crtc;
			break;
		}
	}
	if (first_active_crtc != crtc)
		return;

	n = vop2->data->dump_regs_size;
	for (i = 0; i < n; i++) {
		res = vop2_get_resource(vop2, &regs[i]);

		offset = regs[i].offset;
		offset_addr = res->res->start + offset;

		len = 128;
		if (regs[i].size)
			len = regs[i].size >> 2;
		DEBUG_PRINT("\n%s:\n", regs[i].name);
		for (j = 0; j < len;) {
			DEBUG_PRINT("%08x:  %08x %08x %08x %08x\n", (u32)offset_addr + j * 4,
				    readl(res->regs + offset + (4 * j)),
				    readl(res->regs + offset + (4 * (j + 1))),
				    readl(res->regs + offset + (4 * (j + 2))),
				    readl(res->regs + offset + (4 * (j + 3))));
			j += 4;
		}
	}
}

static void vop2_crtc_active_regs_dump(struct drm_crtc *crtc, struct seq_file *s)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	struct drm_crtc_state *cstate = crtc->state;
	const struct vop_dump_regs *regs = vop2->data->dump_regs;
	uint32_t len = 128;
	unsigned int n, i, j;
	resource_size_t offset_addr = 0;
	uint32_t offset = 0;
	struct drm_crtc *first_active_crtc = NULL;
	struct vop2_resource *res;

	if (!cstate->active)
		return;

	/* only need to dump once at first active crtc for vop2 */
	for (i = 0; i < vop2_data->nr_vps; i++) {
		if (vop2->vps[i].rockchip_crtc.crtc.state &&
		    vop2->vps[i].rockchip_crtc.crtc.state->active) {
			first_active_crtc = &vop2->vps[i].rockchip_crtc.crtc;
			break;
		}
	}
	if (first_active_crtc != crtc)
		return;

	n = vop2->data->dump_regs_size;
	for (i = 0; i < n; i++) {
		res = vop2_get_resource(vop2, &regs[i]);

		offset = regs[i].offset;
		offset_addr = res->res->start + offset;

		if (regs[i].state.mask &&
		    REG_GET(res->regs, regs[i].state) != regs[i].enable_state)
			continue;
		len = 128;
		if (regs[i].size)
			len = regs[i].size >> 2;
		DEBUG_PRINT("\n%s:\n", regs[i].name);
		for (j = 0; j < len;) {
			DEBUG_PRINT("%08x:  %08x %08x %08x %08x\n", (u32)offset_addr + j * 4,
				    readl(res->regs + offset + (4 * j)),
				    readl(res->regs + offset + (4 * (j + 1))),
				    readl(res->regs + offset + (4 * (j + 2))),
				    readl(res->regs + offset + (4 * (j + 3))));
			j += 4;
		}
	}
}

static int vop2_crtc_regs_write(struct drm_crtc *crtc, phys_addr_t address, u32 val)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct drm_crtc_state *cstate = crtc->state;
	void __iomem *regs;
	struct vop2_resource *resources[4] = {&vop2->base_res,
					      &vop2->lut_res,
					      &vop2->acm_res,
					      &vop2->sharp_res};
	u32 offset = 0, i = 0, res_num = ARRAY_SIZE(resources);

	if (!cstate->active) {
		DRM_DEV_ERROR(vop2->dev, "Video port%d is disabled\n", vp->id);
		return -EINVAL;
	}

	for (i = 0; i < res_num; i++) {
		if (resources[i]->res && address >= resources[i]->res->start &&
		    address < resources[i]->res->end) {
			regs = resources[i]->regs;
			offset = address - resources[i]->res->start;

			writel(val, regs + offset);
			return 0;
		}
	}

	DRM_ERROR("unsupported address: %pa\n", &address);

	return -ENXIO;
}

static int vop2_gamma_show(struct seq_file *s, void *data)
{
	struct drm_info_node *node = s->private;
	struct vop2 *vop2 = node->info_ent->data;
	int i, j;

	for (i = 0; i < vop2->data->nr_vps; i++) {
		struct vop2_video_port *vp = &vop2->vps[i];
		const struct vop2_video_port_data *vp_data = &vop2->data->vp[i];

		if (!vp->lut || !vp->gamma_lut_active ||
		    !vop2->lut_res.regs || !vp->rockchip_crtc.crtc.state->enable) {
			DEBUG_PRINT("Video port%d gamma disabled\n", vp->id);
			continue;
		}
		DEBUG_PRINT("Video port%d gamma:\n", vp->id);
		for (j = 0; j < vp_data->gamma_lut_len; j++) {
			if (j % 8 == 0)
				DEBUG_PRINT("\n");
			DEBUG_PRINT("0x%08x ", vp->lut[j]);
		}
		DEBUG_PRINT("\n");
	}

	return 0;
}

static int vop2_cubic_lut_show(struct seq_file *s, void *data)
{
	struct drm_info_node *node = s->private;
	struct vop2 *vop2 = node->info_ent->data;
	struct rockchip_drm_private *private = vop2->drm_dev->dev_private;
	int i, j;

	for (i = 0; i < vop2->data->nr_vps; i++) {
		struct vop2_video_port *vp = &vop2->vps[i];

		if ((!vp->cubic_lut_gem_obj && !private->cubic_lut[vp->id].enable) ||
		    !vp->cubic_lut || !vp->rockchip_crtc.crtc.state->enable) {
			DEBUG_PRINT("Video port%d cubic lut disabled\n", vp->id);
			continue;
		}
		DEBUG_PRINT("Video port%d cubic lut:\n", vp->id);
		for (j = 0; j < vp->cubic_lut_len; j++) {
			DEBUG_PRINT("%04d: 0x%04x 0x%04x 0x%04x\n", j,
				    vp->cubic_lut[j].red,
				    vp->cubic_lut[j].green,
				    vp->cubic_lut[j].blue);
		}
		DEBUG_PRINT("\n");
	}

	return 0;
}

static void rockchip_drm_vop2_pixel_shift_duplicate_commit(struct drm_device *dev)
{
	struct drm_atomic_state *state;
	struct drm_mode_config *mode_config = &dev->mode_config;
	int ret;

	drm_modeset_lock_all(dev);

	state = drm_atomic_helper_duplicate_state(dev, mode_config->acquire_ctx);
	if (IS_ERR(state))
		goto unlock;

	state->acquire_ctx = mode_config->acquire_ctx;

	ret = drm_atomic_commit(state);
	WARN_ON(ret == -EDEADLK);
	if (ret)
		DRM_DEV_ERROR(dev->dev, "Failed to update pixel shift frame\n");

	drm_atomic_state_put(state);
unlock:
	drm_modeset_unlock_all(dev);
}

static void rockchip_drm_vop2_pixel_shift_commit(struct drm_device *dev, struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct vop2 *vop2 = vp->vop2;
	int vp_id = vp->id;

	if (vop2->active_vp_mask & BIT(vp_id)) {
		rockchip_drm_dbg(vop2->dev, VOP_DEBUG_PIXEL_SHIFT, "vop2 pixel shift x:%d, y:%d",
				 vcstate->shift_x, vcstate->shift_y);
		rockchip_drm_vop2_pixel_shift_duplicate_commit(dev);
	}
}

static void pixel_shift_work(struct work_struct *work)
{
	struct pixel_shift_data *data;
	struct drm_crtc *crtc;
	struct drm_device *drm_dev;

	data = container_of(to_delayed_work(work), struct pixel_shift_data, pixel_shift_work);
	crtc = data->crtc;
	drm_dev = crtc->dev;

	if (data->crtc_update_count == data->last_crtc_update_count)
		rockchip_drm_vop2_pixel_shift_commit(drm_dev, crtc);
}

static ssize_t pixel_shift_store(struct device *dev, struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct drm_crtc *crtc = dev_get_drvdata(dev);
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct drm_device *drm_dev = vop2->drm_dev;
	struct rockchip_crtc_state *vcstate;
	int shift_x = 0, shift_y = 0;
	int ret;

	ret = sscanf(buf, "%d%d", &shift_x, &shift_y);
	/* Unable to move toward negative coordinates */
	if (ret != 2 || shift_x < 0 || shift_y < 0) {
		DRM_DEV_ERROR(drm_dev->dev, "Invalid input");
		return count;
	}

	vcstate = to_rockchip_crtc_state(crtc->state);
	vcstate->shift_x = shift_x;
	vcstate->shift_y = shift_y;

	if (!delayed_work_pending(&vp->pixel_shift.pixel_shift_work)) {
		vp->pixel_shift.last_crtc_update_count = vp->pixel_shift.crtc_update_count;
		schedule_delayed_work(&vp->pixel_shift.pixel_shift_work, msecs_to_jiffies(100));
	}

	return count;
}

static ssize_t pixel_shift_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct drm_crtc *crtc = dev_get_drvdata(dev);
	struct rockchip_crtc_state *vcstate;
	int shift_x = 0, shift_y = 0;

	vcstate = to_rockchip_crtc_state(crtc->state);
	shift_x = vcstate->shift_x;
	shift_y = vcstate->shift_y;

	return sprintf(buf, "shift_x:%d, shift_y:%d\n", shift_x, shift_y);
}

static DEVICE_ATTR_RW(pixel_shift);

static int vop2_pixel_shift_sysfs_init(struct device *dev, struct drm_crtc *crtc)
{
	struct vop2 *vop2;
	struct vop2_video_port *vp;
	int ret;

	vp = to_vop2_video_port(crtc);
	vop2 = vp->vop2;

	if (!vp->pixel_shift.enable)
		return 0;

	ret = device_create_file(dev, &dev_attr_pixel_shift);
	if (ret) {
		DRM_DEV_ERROR(vop2->dev, "failed to create pixel_shift for vp%d\n", vp->id);
		goto disable;
	}

	vp->pixel_shift.crtc = crtc;
	INIT_DELAYED_WORK(&vp->pixel_shift.pixel_shift_work, pixel_shift_work);

	return 0;

disable:
	vp->pixel_shift.enable = false;
	return ret;
}

static int vop2_pixel_shift_sysfs_fini(struct device *dev, struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);

	if (vp->pixel_shift.enable)
		device_remove_file(dev, &dev_attr_pixel_shift);
	return 0;
}

static void vop2_luma_avg_control(struct drm_crtc *crtc, bool enable)
{
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	int i;

	for (i = 0; i < vop2->data->nr_vps; i++) {
		if (&vop2->vps[i] == vp)
			vop2->vps[i].luma_avg_en = !!enable;
		else
			vop2->vps[i].luma_avg_en = false;
	}

	if (enable) {
		VOP_CTRL_SET(vop2, yavg_regdone_imd, 1);
		VOP_CTRL_SET(vop2, yavg_port_sel, vp->id);
		VOP_CTRL_SET(vop2, yavg_yuv_mode_en, is_yuv_output(vcstate->bus_format));
		VOP_CTRL_SET(vop2, yavg_div_width, 0x100000 / crtc->state->mode.hdisplay);
		VOP_CTRL_SET(vop2, yavg_div_height, 0x100000 / crtc->state->mode.vdisplay);
		VOP_CTRL_SET(vop2, yavg_en, 1);
	} else {
		VOP_CTRL_SET(vop2, yavg_en, 0);
	}
}

static ssize_t luma_avg_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct drm_crtc *crtc = dev_get_drvdata(dev);
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	int enable;
	int ret;

	ret = kstrtoint(buf, 10, &enable);
	if (ret) {
		drm_err(vop2, "Invalid input");
		return count;
	}

	if (!crtc->state->active) {
		drm_info(vop2, "Video port%d disabled\n", vp->id);
		return count;
	}

	vop2_luma_avg_control(crtc, !!enable);

	return count;
}

static ssize_t luma_avg_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct drm_crtc *crtc = dev_get_drvdata(dev);
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	int val = -1;

	if (crtc->state->active)
		val = VOP_CTRL_GET(vop2, yavg_frame_out);

	return sysfs_emit(buf, "%d\n", val);
}

static DEVICE_ATTR_RW(luma_avg);

static int vop2_crtc_sysfs_init(struct device *dev, struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	int ret;

	ret = vop2_pixel_shift_sysfs_init(dev, crtc);
	if (ret)
		drm_err(vp->vop2, "Failed to create pixle shift node\n");
	if (vp->vop2->data->ctrl->yavg_en.mask) {
		ret = device_create_file(dev, &dev_attr_luma_avg);
		if (ret)
			drm_err(vp->vop2, "Failed to create luma avg node\n");
	}

	return ret;
}

static int vop2_crtc_sysfs_fini(struct device *dev, struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	int ret;

	if (vp->vop2->data->ctrl->yavg_en.mask)
		device_remove_file(dev, &dev_attr_luma_avg);
	ret = vop2_pixel_shift_sysfs_fini(dev, crtc);

	return ret;
}

#undef DEBUG_PRINT


/*
 * Region CRC data access, exported to the debugfs interface through the
 * rockchip_crtc_crc_funcs callbacks.  All hardware/lock handling stays
 * here; the debugfs side only parses input and prints snapshots.
 */
static int vop2_crc_get_region_count(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);

	return vp->vop2->data->crc_region_nr;
}

/*
 * Latch crc_target_win from the source name snapshotted by the debugfs
 * layer under crc->lock.  NULL (no source set, or "auto"/"crtc") selects
 * the CRTC block's arrays; a plane name selects that window's arrays.
 * When crc/data is open crc_source_win takes priority, so a stale
 * crc_target_win is harmless — but latching it here keeps the pre-activation
 * path (region/key config before crc/data open) consistent with crc->source.
 */
static void vop2_crc_set_target_win(struct drm_crtc *crtc, const char *source_name)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2_win *win = source_name ?
		vop2_find_win_by_name(vp->vop2, source_name) : NULL;
	unsigned long flags;

	spin_lock_irqsave(&vp->vop2->irq_lock, flags);
	vp->crc_target_win = win;
	spin_unlock_irqrestore(&vp->vop2->irq_lock, flags);
}

static bool vop2_crc_source_active(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	unsigned long flags;
	bool active;

	/*
	 * Sample under irq_lock like crc_active: it is latched/cleared
	 * alongside it by set_crc_source(), and the encoder source is
	 * active too (crc_encoder_source) — its regions run in the DP
	 * sink, but the config arrays are still the ones shown here.
	 */
	spin_lock_irqsave(&vp->vop2->irq_lock, flags);
	active = vp->crc_active || vp->crc_encoder_source;
	spin_unlock_irqrestore(&vp->vop2->irq_lock, flags);

	return active;
}

static void vop2_crc_get_region(struct drm_crtc *crtc,
				struct rockchip_crc_region snap[ROCKCHIP_CRC_REGION_NR],
				u32 mismatch_cnt[ROCKCHIP_CRC_REGION_NR],
				u32 freeze_cnt[ROCKCHIP_CRC_REGION_NR])
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct vop2_crc_src src;
	unsigned long flags;
	int nr = vop2->data->crc_region_nr;

	/* snapshot under irq_lock: the IRQ handler bumps the counters and
	 * debugfs writers update the regions under it
	 */
	spin_lock_irqsave(&vop2->irq_lock, flags);
	vop2_crc_resolve_target(vp, &src);
	memcpy(snap, src.regions, nr * sizeof(*snap));
	memcpy(mismatch_cnt, src.mismatch_cnt, nr * sizeof(*mismatch_cnt));
	memcpy(freeze_cnt, src.freeze_cnt, nr * sizeof(*freeze_cnt));
	spin_unlock_irqrestore(&vop2->irq_lock, flags);
}

static void vop2_crc_get_key(struct drm_crtc *crtc,
			     u32 key_values[ROCKCHIP_CRC_KEY_VALUE_NR], u32 *key_tie)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2_crc_src src;
	unsigned long flags;

	spin_lock_irqsave(&vp->vop2->irq_lock, flags);
	vop2_crc_resolve_target(vp, &src);
	memcpy(key_values, src.key_values, ROCKCHIP_CRC_KEY_VALUE_NR * sizeof(*key_values));
	*key_tie = *src.key_tie;
	spin_unlock_irqrestore(&vp->vop2->irq_lock, flags);
}

static void vop2_crc_get_freeze(struct drm_crtc *crtc,
				bool freeze_en[ROCKCHIP_CRC_REGION_NR],
				u32 freeze_cnt[ROCKCHIP_CRC_REGION_NR],
				u32 *freeze_num, bool *global_freeze_en,
				u32 *global_freeze_cnt)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct vop2_crc_src src;
	unsigned long flags;
	int nr = vop2->data->crc_region_nr;
	int i;

	spin_lock_irqsave(&vop2->irq_lock, flags);
	vop2_crc_resolve_target(vp, &src);
	*freeze_num = *src.freeze_num;
	*global_freeze_en = *src.global_freeze_en;
	*global_freeze_cnt = *src.global_freeze_cnt;
	for (i = 0; i < nr; i++) {
		freeze_en[i] = src.regions[i].freeze_en;
		freeze_cnt[i] = src.freeze_cnt[i];
	}
	spin_unlock_irqrestore(&vop2->irq_lock, flags);
}

static int vop2_crc_set_region(struct drm_crtc *crtc, int idx,
			       const struct rockchip_crc_region *region)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2_crc_src src;
	unsigned long flags;
	int i;

	spin_lock_irqsave(&vp->vop2->irq_lock, flags);
	vop2_crc_resolve_target(vp, &src);

	/*
	 * The KEY_VALUE0~3 pool is shared by all regions of a block and
	 * exists in one format only (expanded-word when any COLOR region
	 * is active), so COLOR and ALPHA keys cannot be mixed within the
	 * same block; reject the write instead of silently corrupting the
	 * other regions' key values.
	 */
	for (i = 0; i < vp->vop2->data->crc_region_nr; i++) {
		if (i == idx || !src.regions[i].enable)
			continue;
		if (src.regions[i].key_mode != ROCKCHIP_CRC_KEY_OFF &&
		    region->key_mode != ROCKCHIP_CRC_KEY_OFF &&
		    src.regions[i].key_mode != region->key_mode) {
			spin_unlock_irqrestore(&vp->vop2->irq_lock, flags);
			return -EINVAL;
		}
	}

	src.regions[idx] = *region;
	spin_unlock_irqrestore(&vp->vop2->irq_lock, flags);

	/*
	 * Reprogram the active CRC block; if not active, the config is
	 * picked up by set_crc_source when crc/data is opened.  Skip when
	 * the CRTC is off: the block was quiesced by atomic_disable() and
	 * the VOP may be unpowered — atomic_enable() re-arms it from the
	 * arrays.  crtc->state is read safely here: the debugfs writer
	 * holds crtc->mutex across the call (see rockchip_drm_crc.c).
	 */
	if (READ_ONCE(vp->crc_active) && crtc->state->active)
		vop2_crc_config(vp);

	return 0;
}

static void vop2_crc_set_key(struct drm_crtc *crtc, const u32 *vals, int n, u32 tie_val,
			     bool tie_set)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2_crc_src src;
	unsigned long flags;

	spin_lock_irqsave(&vp->vop2->irq_lock, flags);
	vop2_crc_resolve_target(vp, &src);

	/*
	 * The pool is fully replaced only when plain values are given, so
	 * writing "key-tie=VAL" alone keeps the current pool/en bits;
	 * when values are written, unused slots are cleared so they don't
	 * show stale values in crc_key (hardware never consumes them,
	 * key_value_en only arms the written ones).
	 */
	if (n > 0) {
		int j;

		memset(src.key_values, 0, sizeof(src.key_values[0]) * ROCKCHIP_CRC_KEY_VALUE_NR);
		memcpy(src.key_values, vals, n * sizeof(src.key_values[0]));

		*src.key_value_en = 0;
		for (j = 0; j < n; j++)
			*src.key_value_en |= BIT(j);
	}
	if (tie_set)
		*src.key_tie = tie_val;
	spin_unlock_irqrestore(&vp->vop2->irq_lock, flags);

	/*
	 * Reprogram only while the CRTC is on (the VOP may be unpowered).
	 * crtc->state is read safely: the debugfs writer holds
	 * crtc->mutex across the call (see rockchip_drm_crc.c).
	 */
	if (READ_ONCE(vp->crc_active) && crtc->state->active)
		vop2_crc_config(vp);
}

static void vop2_crc_set_freeze(struct drm_crtc *crtc, u32 freeze_num,
				int global_en)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2_crc_src src;
	unsigned long flags;

	spin_lock_irqsave(&vp->vop2->irq_lock, flags);
	vop2_crc_resolve_target(vp, &src);
	*src.freeze_num = freeze_num;
	/* global_en < 0 means the "global=" keyword was absent: keep current */
	if (global_en >= 0)
		*src.global_freeze_en = !!global_en;
	spin_unlock_irqrestore(&vp->vop2->irq_lock, flags);

	/*
	 * Reprogram only while the CRTC is on (the VOP may be unpowered).
	 * crtc->state is read safely: the debugfs writer holds
	 * crtc->mutex across the call (see rockchip_drm_crc.c).
	 */
	if (READ_ONCE(vp->crc_active) && crtc->state->active)
		vop2_crc_config(vp);
}

static const struct rockchip_crtc_crc_funcs vop2_crtc_crc_funcs = {
	.get_region_count = vop2_crc_get_region_count,
	.source_active = vop2_crc_source_active,
	.resolve_target = vop2_crc_set_target_win,
	.get_region = vop2_crc_get_region,
	.get_key = vop2_crc_get_key,
	.get_freeze = vop2_crc_get_freeze,
	.set_region = vop2_crc_set_region,
	.set_key = vop2_crc_set_key,
	.set_freeze = vop2_crc_set_freeze,
};

static struct drm_info_list vop2_debugfs_files[] = {
	{ "gamma_lut", vop2_gamma_show, 0, NULL },
	{ "cubic_lut", vop2_cubic_lut_show, 0, NULL },
};

static int vop2_crtc_late_register(struct drm_crtc *crtc)
{
	struct drm_minor *minor = crtc->dev->primary;
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	int ret, i;
	char name[12];

	snprintf(name, sizeof(name), "video_port%d", vp->id);
	vp->debugfs = debugfs_create_dir(name, minor->debugfs_root);
	if (!vp->debugfs)
		return -ENOMEM;

	vp->debugfs_files = devm_kmemdup(vop2->dev, vop2_debugfs_files, sizeof(vop2_debugfs_files),
					 GFP_KERNEL);
	if (!vp->debugfs_files) {
		ret = -ENOMEM;
		goto remove;
	}
#if defined(CONFIG_ROCKCHIP_DRM_DEBUG)
	rockchip_drm_add_dump_buffer(crtc, vp->debugfs);
	rockchip_drm_debugfs_add_color_bar(crtc, vp->debugfs);
	rockchip_drm_debugfs_add_regs_write(crtc, vp->debugfs);
	if (vp->regs->calc_aclk_cnt.mask)
		rockchip_drm_debugfs_add_aclk_rate(crtc, vp->debugfs);
	if (vp->regs->calc_dclk_cnt.mask)
		rockchip_drm_debugfs_add_dclk_rate(crtc, vp->debugfs);
	if (vop2->data->vp[vp->id].feature & VOP_FEATURE_DOVI)
		rockchip_drm_debugfs_add_dovi_mode(crtc, vp->debugfs);
	if (vop2->data->crc_region_nr)
		rockchip_drm_crc_debugfs_init(crtc, vp->debugfs);
#endif
	for (i = 0; i < ARRAY_SIZE(vop2_debugfs_files); i++)
		vp->debugfs_files[i].data = vop2;

	drm_debugfs_create_files(vp->debugfs_files,
				 ARRAY_SIZE(vop2_debugfs_files),
				 vp->debugfs,
				 minor);
	return 0;
remove:
	debugfs_remove(vp->debugfs);
	vp->debugfs = NULL;
	return ret;
}

static void vop2_crtc_early_unregister(struct drm_crtc *crtc)
{
	struct drm_minor *minor = crtc->dev->primary;
	struct vop2_video_port *vp = to_vop2_video_port(crtc);

	drm_debugfs_remove_files(vp->debugfs_files, ARRAY_SIZE(vop2_debugfs_files), vp->debugfs, minor);
	debugfs_remove_recursive(vp->debugfs);
}

static enum drm_mode_status
vop2_crtc_mode_valid(struct drm_crtc *crtc, const struct drm_display_mode *mode)
{
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	int request_clock = mode->clock;
	int clock;
	uint8_t active_vp_mask = vop2->active_vp_mask;

	/*
	 * For RK3588, VP0 and VP1 will be both used in splice mode. All display
	 * modes of the right VP should be set as invalid when vop2 is working in
	 * splice mode.
	 */
	if (vp->splice_mode_right) {
		DRM_DEV_DEBUG(vop2->dev, "vp%d is in splice mode right\n", vp->id);
		return MODE_BAD;
	}

	if ((active_vp_mask & BIT(ROCKCHIP_VOP_VP1)) && !vcstate->splice_mode &&
	    mode->hdisplay > VOP2_MAX_VP_OUTPUT_WIDTH) {
		DRM_DEV_DEBUG(vop2->dev, "can not support resolution %dx%d, vp1 is busy\n",
			      mode->hdisplay, mode->vdisplay);
		return MODE_BAD;
	}

	if (mode->hdisplay > vp->max_output.width) {
		DRM_DEV_DEBUG(vop2->dev, "hdisplay:%d is out of max_output width:%d\n",
			      mode->hdisplay, vp->max_output.width);
		return MODE_BAD_HVALUE;
	}

	if (mode->flags & DRM_MODE_FLAG_DBLCLK || vcstate->output_if & VOP_OUTPUT_IF_BT656)
		request_clock *= 2;

	/* Pixel rate verify */
	if (request_clock > vp->dclk_max / 1000) {
		DRM_DEV_DEBUG(vop2->dev, "request_clock:%d is out of dclk_max:%ld\n",
			      request_clock, vp->dclk_max / 1000);
		return MODE_CLOCK_HIGH;
	}

	if (mode->clock > VOP2_MAX_DCLK_RATE) {
		if (vop2->version == VOP_VERSION_RK3576)
			request_clock = request_clock >> 1;
		else if (vop2->version == VOP_VERSION_RK3588)
			request_clock = request_clock >> 2;
	}
	if ((vop2_extend_clk_find_by_name(vop2, "hdmi0_phy_pll") ||
	     vop2_extend_clk_find_by_name(vop2, "hdmi1_phy_pll"))) {
		if (mode->clock > VOP2_MAX_DCLK_RATE) {
			clock = rockchip_drm_dclk_round_rate(vop2->version,
							     vp->dclk_parent ? vp->dclk_parent :
							     vp->dclk, request_clock * 1000) / 1000;
		} else {
			/*
			 * If extend_dclk_phy_pll_shared_mode is true, it assume
			 * that any dclk rate support(except RK3588 VP3). Otherwise,
			 * only hdmi can support any dclk rate.
			 */
			if (vop2->extend_phy_pll_shared_mode) {
				if ((vop2->version == VOP_VERSION_RK3588) && vp->id == 3) {
					clock = rockchip_drm_dclk_round_rate(vop2->version,
									     vp->dclk,
									     request_clock * 1000);
					clock /= 1000;
				} else {
					clock = request_clock;
				}
			} else if (vcstate->output_type == DRM_MODE_CONNECTOR_HDMIA) {
				clock = request_clock;
			} else {
				clock = rockchip_drm_dclk_round_rate(vop2->version,
								     vp->dclk_parent ?
								     vp->dclk_parent :
								     vp->dclk,
								     request_clock * 1000) / 1000;
			}
		}
	} else {
		clock = rockchip_drm_dclk_round_rate(vop2->version,
						     vp->dclk_parent ? clk_get_parent(vp->dclk) :
						     vp->dclk, request_clock * 1000) / 1000;
	}

	/*
	 * Hdmi or DisplayPort request a Accurate clock.
	 */
	if (vcstate->output_type == DRM_MODE_CONNECTOR_HDMIA ||
	    vcstate->output_type == DRM_MODE_CONNECTOR_DisplayPort) {
		if (clock != request_clock) {
			DRM_DEV_DEBUG(vop2->dev,
				      "round rate:%d is not equal to request rate:%d\n",
				      clock, request_clock);
			return MODE_CLOCK_RANGE;
		}
	}

	return MODE_OK;
}

struct vop2_bandwidth {
	size_t bandwidth;
	int y1;
	int y2;
};

static int vop2_bandwidth_cmp(const void *a, const void *b)
{
	struct vop2_bandwidth *pa = (struct vop2_bandwidth *)a;
	struct vop2_bandwidth *pb = (struct vop2_bandwidth *)b;

	return pa->y1 - pb->y2;
}

static size_t vop2_plane_line_bandwidth(struct drm_plane_state *pstate)
{
	struct vop2_plane_state *vpstate = to_vop2_plane_state(pstate);
	struct drm_framebuffer *fb = pstate->fb;
	struct drm_rect *dst = &vpstate->dest;
	struct drm_rect *src = &vpstate->src;
	int bpp = rockchip_drm_get_bpp(fb->format);
	int src_width = drm_rect_width(src) >> 16;
	int src_height = drm_rect_height(src) >> 16;
	int dst_width = drm_rect_width(dst);
	int dst_height = drm_rect_height(dst);
	int vskiplines = scl_get_vskiplines(src_height, dst_height);
	size_t bandwidth;

	if (src_width <= 0 || src_height <= 0 || dst_width <= 0 ||
	    dst_height <= 0 || !bpp)
		return 0;

	bandwidth = src_width * bpp / 8;

	bandwidth = bandwidth * src_width / dst_width;
	bandwidth = bandwidth * src_height / dst_height;
	if (vskiplines == 2 && vpstate->afbc_en == 0)
		bandwidth /= 2;
	else if (vskiplines == 4 && vpstate->afbc_en == 0)
		bandwidth /= 4;

	return bandwidth;
}

static u64 vop2_calc_max_bandwidth(struct vop2_bandwidth *bw, int start,
				   int count, int y2)
{
	u64 max_bandwidth = 0;
	int i;

	for (i = start; i < count; i++) {
		u64 bandwidth = 0;

		if (bw[i].y1 > y2)
			continue;
		bandwidth = bw[i].bandwidth;
		bandwidth += vop2_calc_max_bandwidth(bw, i + 1, count,
						    min(bw[i].y2, y2));

		if (bandwidth > max_bandwidth)
			max_bandwidth = bandwidth;
	}

	return max_bandwidth;
}

static size_t vop2_crtc_bandwidth(struct drm_crtc *crtc,
				  struct drm_crtc_state *crtc_state,
				  struct dmcfreq_vop_info *vop_bw_info)
{
	struct drm_display_mode *adjusted_mode = &crtc->state->adjusted_mode;
	uint16_t htotal = adjusted_mode->crtc_htotal;
	uint16_t vdisplay = adjusted_mode->crtc_vdisplay;
	int clock = adjusted_mode->crtc_clock;
	struct vop2_plane_state *vpstate;
	struct drm_plane_state *pstate;
	struct vop2_bandwidth *pbandwidth;
	struct drm_plane *plane;
	u64 line_bw_mbyte = 0;
	int8_t cnt = 0, plane_num = 0;

	if (!htotal || !vdisplay)
		return 0;

	/*
	 * userspace maybe want to change some property and commit new frame
	 * without any plane, so we need use api drm_atomic_crtc_for_each_plane
	 * to get current plane or bandwidth info correctly.
	 */
	drm_atomic_crtc_for_each_plane(plane, crtc) {
		pstate = plane->state;
		if (!pstate || pstate->crtc != crtc || !pstate->fb)
			continue;

		plane_num++;
	}

	vop_bw_info->plane_num += plane_num;
	pbandwidth = kmalloc_array(plane_num, sizeof(*pbandwidth),
				   GFP_KERNEL);
	if (!pbandwidth)
		return -ENOMEM;

	drm_atomic_crtc_for_each_plane(plane, crtc) {
		int act_w, act_h, bpp, afbc_fac;
		int fps = drm_mode_vrefresh(adjusted_mode);
		pstate = plane->state;

		if (!pstate || pstate->crtc != crtc || !pstate->fb)
			continue;

		/* This is an empirical value, if it's afbc format, the frame buffer size div 2 */
		afbc_fac = rockchip_afbc(plane, pstate->fb->modifier) ? 2 : 1;

		vpstate = to_vop2_plane_state(pstate);
		pbandwidth[cnt].y1 = vpstate->dest.y1;
		pbandwidth[cnt].y2 = vpstate->dest.y2;
		pbandwidth[cnt++].bandwidth = vop2_plane_line_bandwidth(pstate) / afbc_fac;

		act_w = drm_rect_width(&pstate->src) >> 16;
		act_h = drm_rect_height(&pstate->src) >> 16;
		if (pstate->fb->format->is_yuv && (act_w > 2560 || act_h > 2560))
			vop_bw_info->plane_num_4k++;

		bpp = rockchip_drm_get_bpp(pstate->fb->format);

		vop_bw_info->frame_bw_mbyte += act_w * act_h / 1000 * bpp / 8 * fps / 1000 / afbc_fac;
	}

	sort(pbandwidth, cnt, sizeof(pbandwidth[0]), vop2_bandwidth_cmp, NULL);

	line_bw_mbyte = vop2_calc_max_bandwidth(pbandwidth, 0, cnt, vdisplay);
	kfree(pbandwidth);
	/*
	 * line_bandwidth(MB/s)
	 *    = line_bandwidth / line_time
	 *    = line_bandwidth(Byte) * clock(KHZ) / 1000 / htotal
	 */
	line_bw_mbyte *= clock;
	do_div(line_bw_mbyte, htotal * 1000);
	vop_bw_info->line_bw_mbyte = line_bw_mbyte;

	return 0;
}

static void vop2_crtc_close(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;

	if (!crtc)
		return;

	mutex_lock(&vop2->vop2_lock);
	if (!vop2->is_enabled) {
		mutex_unlock(&vop2->vop2_lock);
		return;
	}

	vop2_disable_all_planes_for_crtc(crtc);
	mutex_unlock(&vop2->vop2_lock);
}

static void vop2_crtc_te_handler(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;

	if (!crtc || !crtc->state->active)
		return;

	VOP_MODULE_SET(vop2, vp, edpi_wms_fs, 1);
}

static int vop2_crtc_set_color_bar(struct drm_crtc *crtc, enum rockchip_color_bar_mode mode)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	int ret = 0;

	if (!crtc->state->active) {
		DRM_INFO("Video port%d disabled\n", vp->id);
		return -EINVAL;
	}

	switch (mode) {
	case ROCKCHIP_COLOR_BAR_OFF:
		DRM_INFO("disable color bar in VP%d\n", vp->id);
		VOP_MODULE_SET(vop2, vp, color_bar_en, 0);
		vop2_cfg_done(crtc);
		break;
	case ROCKCHIP_COLOR_BAR_HORIZONTAL:
		DRM_INFO("enable horizontal color bar in VP%d\n", vp->id);
		VOP_MODULE_SET(vop2, vp, color_bar_mode, 0);
		VOP_MODULE_SET(vop2, vp, color_bar_en, 1);
		vop2_cfg_done(crtc);
		break;
	case ROCKCHIP_COLOR_BAR_VERTICAL:
		DRM_INFO("enable vertical color bar in VP%d\n", vp->id);
		VOP_MODULE_SET(vop2, vp, color_bar_mode, 1);
		VOP_MODULE_SET(vop2, vp, color_bar_en, 1);
		vop2_cfg_done(crtc);
		break;
	case ROCKCHIP_COLOR_BAR_HORIZONTAL_COLOR_GRADIENT:
		DRM_INFO("enable horizontal color gradient in VP%d\n", vp->id);
		VOP_MODULE_SET(vop2, vp, color_bar_mode, 2);
		VOP_MODULE_SET(vop2, vp, color_bar_en, 1);
		vop2_cfg_done(crtc);
		break;
	case ROCKCHIP_COLOR_BAR_VERTICAL_COLOR_GRADIENT:
		DRM_INFO("enable vertical color gradient in VP%d\n", vp->id);
		VOP_MODULE_SET(vop2, vp, color_bar_mode, 3);
		VOP_MODULE_SET(vop2, vp, color_bar_en, 1);
		vop2_cfg_done(crtc);
		break;
	case ROCKCHIP_COLOR_BAR_MUTANT:
		DRM_INFO("enable mutant color in VP%d\n", vp->id);
		VOP_MODULE_SET(vop2, vp, color_bar_mode, 4);
		VOP_MODULE_SET(vop2, vp, color_bar_en, 1);
		vop2_cfg_done(crtc);
		break;
	case ROCKCHIP_COLOR_BAR_FIX0:
		DRM_INFO("enable fix black color in VP%d\n", vp->id);
		VOP_MODULE_SET(vop2, vp, color_bar_mode, 5);
		VOP_MODULE_SET(vop2, vp, color_bar_en, 1);
		vop2_cfg_done(crtc);
		break;
	case ROCKCHIP_COLOR_BAR_FIX1:
		DRM_INFO("enable fix white color in VP%d\n", vp->id);
		VOP_MODULE_SET(vop2, vp, color_bar_mode, 6);
		VOP_MODULE_SET(vop2, vp, color_bar_en, 1);
		vop2_cfg_done(crtc);
		break;
	default:
		DRM_INFO("Unsupported color bar mode\n");
		ret = -EINVAL;
		break;
	}

	return ret;
}

static int vop2_crtc_get_crc(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_crc_regs *crc;
	struct vop2_win *win;
	u32 crc32 = 0;
	unsigned long flags;

	if (!crtc->crc.opened)
		return 0;

	if (!vop2_data->crc_sources)
		return -ENODEV;

	/*
	 * Sample crc_encoder_source / crc_source_win / crc_active together
	 * under irq_lock: set_crc_source() updates all three under the same
	 * lock in two critical sections (clear first, then latch the new
	 * source).  Reading them individually with READ_ONCE could observe
	 * the in-between state (encoder_source still false, source_win
	 * already NULL, crc_active NULL) and reach the non-region
	 * path, which reads one word — but the encoder source's values_cnt
	 * is 3, so drm_crtc_add_crc_entry() would memcpy 12 bytes from a
	 * 4-byte stack variable, leaking kernel stack data.
	 */
	spin_lock_irqsave(&vop2->irq_lock, flags);
	if (vp->crc_encoder_source) {
		spin_unlock_irqrestore(&vop2->irq_lock, flags);
		return 0;
	}
	win = vp->crc_source_win;
	crc = vp->crc_active;
	spin_unlock_irqrestore(&vop2->irq_lock, flags);

	if (win) {
		/* This plane is not attach to current vp or disabled */
		if (!(vp->enabled_win_mask & BIT(win->phys_id)))
			return 0;

		if (vop2_data->crc_region_nr) {
			u32 crcs[1 + ROCKCHIP_CRC_REGION_NR];

			if (!win->crc)
				return 0;

			vop2_crc_read_frame_values(vop2, win->crc, crcs);
			drm_crtc_add_crc_entry(crtc, true, vp->crc_frame_num++, crcs);
		} else {
			crc32 = vop2_readl(vop2, win->crc_value_offset);
			drm_crtc_add_crc_entry(crtc, true, vp->crc_frame_num++, &crc32);
		}
	} else if (vop2_data->crc_region_nr && crc) {
		u32 crcs[1 + ROCKCHIP_CRC_REGION_NR];

		vop2_crc_read_frame_values(vop2, crc, crcs);
		drm_crtc_add_crc_entry(crtc, true, vp->crc_frame_num++, crcs);
	} else if (!vop2_data->crc_region_nr) {
		crc32 = VOP_MODULE_GET(vop2, vp, crc_val);
		drm_crtc_add_crc_entry(crtc, true, vp->crc_frame_num++, &crc32);
	}
	/*
	 * else: region-capable VOP with no block attached — the source is
	 * being switched (crc_source_win already cleared, crc_active not yet
	 * latched by a concurrent set_crc_source) or is the encoder, whose
	 * entries are added by the DP controller.  values_cnt for these
	 * sources is 1 + crc_region_nr, so feeding the single crc32 word to
	 * drm_crtc_add_crc_entry() would over-read the stack buffer; skip
	 * the frame instead.
	 */

	return 0;
}

static void vop2_iommu_fault_handler(struct drm_crtc *crtc, struct iommu_domain *iommu)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct drm_device *drm_dev = vop2->drm_dev;
	struct rockchip_drm_private *private = drm_dev->dev_private;

	if (!vop2->report_iommu_fault)
		return;

	vop2->iommu_fault_in_progress = true;

	rockchip_drm_send_error_event(private, ROCKCHIP_DRM_ERROR_EVENT_IOMMU_FAULT);
}

#if defined(CONFIG_ROCKCHIP_DRM_DEBUG)
static unsigned long vop2_crtc_get_aclk_rate(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	unsigned long rate, count;

	/* not support */
	if (!vp->regs->calc_aclk_cnt.mask)
		return 0;

	VOP_MODULE_SET(vop2, vp, calc_clk_en, 1);

	usleep_range(500, 1000);
	count = VOP_MODULE_GET(vop2, vp, calc_aclk_cnt);
	rate = clk_get_rate(vop2->hclk);

	/* calc_aclk_cnt is the count number when hclk counts to 5000 */
	rate = rate / 5000 * count;

	VOP_MODULE_SET(vop2, vp, calc_clk_en, 0);

	return rate;
}

static unsigned long vop2_crtc_get_dclk_rate(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	unsigned long rate, count;

	/* not support */
	if (!vp->regs->calc_dclk_cnt.mask)
		return 0;

	VOP_MODULE_SET(vop2, vp, calc_clk_en, 1);

	usleep_range(500, 1000);
	count = VOP_MODULE_GET(vop2, vp, calc_dclk_cnt);
	rate = clk_get_rate(vop2->hclk);

	/* calc_dclk_cnt is the count number when hclk counts to 5000 */
	rate = rate / 5000 * count;

	VOP_MODULE_SET(vop2, vp, calc_clk_en, 0);
	return rate;
}
#endif

static const struct rockchip_crtc_funcs private_crtc_funcs = {
	.loader_protect = vop2_crtc_loader_protect,
	.cancel_pending_vblank = vop2_crtc_cancel_pending_vblank,
	.sysfs_init = vop2_crtc_sysfs_init,
	.sysfs_fini = vop2_crtc_sysfs_fini,
	.debugfs_dump = vop2_crtc_debugfs_dump,
	.regs_dump = vop2_crtc_regs_dump,
	.active_regs_dump = vop2_crtc_active_regs_dump,
	.regs_write = vop2_crtc_regs_write,
	.bandwidth = vop2_crtc_bandwidth,
	.crtc_close = vop2_crtc_close,
	.te_handler = vop2_crtc_te_handler,
	.crtc_send_mcu_cmd = vop3_crtc_send_mcu_cmd,
	.wait_vact_end = vop2_crtc_wait_vact_end,
	.crtc_standby = vop2_crtc_standby,
	.crtc_output_post_enable = vop2_crtc_output_post_enable,
	.crtc_output_pre_disable = vop2_crtc_output_pre_disable,
	.crtc_set_color_bar = vop2_crtc_set_color_bar,
	.set_aclk = vop2_set_aclk_rate,
	.get_crc = vop2_crtc_get_crc,
	.iommu_fault_handler = vop2_iommu_fault_handler,
	.crc_funcs = &vop2_crtc_crc_funcs,
#if defined(CONFIG_ROCKCHIP_DRM_DEBUG)
	.crtc_get_aclk_rate = vop2_crtc_get_aclk_rate,
	.crtc_get_dclk_rate = vop2_crtc_get_dclk_rate,
#endif
};

static bool vop2_crtc_mode_fixup(struct drm_crtc *crtc,
				 const struct drm_display_mode *mode,
				 struct drm_display_mode *adj_mode)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct drm_connector *connector;
	struct drm_connector_list_iter conn_iter;
	struct drm_crtc_state *new_crtc_state = container_of(mode, struct drm_crtc_state, mode);
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(new_crtc_state);

	drm_mode_set_crtcinfo(adj_mode, CRTC_INTERLACE_HALVE_V | CRTC_STEREO_DOUBLE);

	/*
	 * For RK3568 and RK3588, the hactive of video timing must
	 * be 4-pixel aligned.
	 */
	if (vop2->version == VOP_VERSION_RK3568 || vop2->version == VOP_VERSION_RK3588) {
		if (adj_mode->crtc_hdisplay % 4) {
			u16 old_hdisplay = adj_mode->crtc_hdisplay;
			u16 align;

			align = 4 - (adj_mode->crtc_hdisplay % 4);
			adj_mode->crtc_hdisplay += align;
			adj_mode->crtc_hsync_start += align;
			adj_mode->crtc_hsync_end += align;
			adj_mode->crtc_htotal += align;

			DRM_WARN("VP%d: hactive need to be aligned with 4-pixel, %d -> %d\n",
				 vp->id, old_hdisplay, adj_mode->crtc_hdisplay);
		}
	}

	/*
	 * When the dsc bpp is less than 9, hdmi output will flash on TV.
	 * It is speculated that the reason is that pixel rate of sink
	 * decoding is not enough.
	 * Taking 8bpp as an example, dsc clk needs to be 1/3 of the input
	 * clk. the theoretical calculation of DEN compression 1/3, at this
	 * time, the clk of vop dsc to hdmi tx can be reduced to about 260M
	 * to meet the 8bpp transmission.
	 * RK3588 dsc clk only supports 1/2 frequency division, so dsc clk
	 * is 1/2 input clk, which needs to increase blank, which is
	 * equivalent to compressing the absolute DEN time. TV is likely to
	 * decode at a decoding rate of around 260M. DEN absolute time
	 * shortening results in abnormal TV decoding.
	 * So the value of hblank needs to be reduced when bpp is below 9.
	 * The measurement can be displayed normally on TV, but reducing
	 * the hblank will result in non-standard timing of the hdmi output.
	 * This may cause compatibility issues and hdmi cts certification
	 * may fail.
	 */
	if (vop2->version == VOP_VERSION_RK3588) {
		if (output_if_is_hdmi(vcstate->output_if)) {
			if (vcstate->dsc_sink_cap.target_bits_per_pixel_x16 < 0x90 &&
			    vcstate->dsc_enable) {
				u8 vrefresh = drm_mode_vrefresh(adj_mode);

				adj_mode->crtc_hsync_start = adj_mode->hdisplay + 10;
				adj_mode->crtc_hsync_end = adj_mode->crtc_hsync_start + 10;
				adj_mode->crtc_htotal = adj_mode->crtc_hsync_end + 10;
				adj_mode->crtc_clock =
					(u32)adj_mode->crtc_htotal * adj_mode->crtc_vtotal *
					vrefresh / 1000;
			}
		}
	}

	if (vop2->version == VOP_VERSION_RK3576) {
		/*
		 * For RK3576 YUV420 output, hden signal introduce one cycle delay,
		 * so we need to adjust hfp and hbp to compatible with this design.
		 */
		if (vcstate->output_mode == ROCKCHIP_OUT_MODE_YUV420) {
			adj_mode->crtc_hsync_start += 2;
			adj_mode->crtc_hsync_end += 2;
		}
		/*
		 * For RK3576 DP output, vp send 2 pixels 1 cycle. So the hactive,
		 * hfp, hsync, hbp should be 2-pixel aligned.
		 */
		if (output_if_is_dp(vcstate->output_if)) {
			adj_mode->crtc_hdisplay += adj_mode->crtc_hdisplay % 2;
			adj_mode->crtc_hsync_start += adj_mode->crtc_hsync_start % 2;
			adj_mode->crtc_hsync_end += adj_mode->crtc_hsync_end % 2;
			adj_mode->crtc_htotal += adj_mode->crtc_htotal % 2;
		}
	}

	if (mode->flags & DRM_MODE_FLAG_DBLCLK || vcstate->output_if & VOP_OUTPUT_IF_BT656)
		adj_mode->crtc_clock *= 2;

	/*
	 * For RK3528 and RK3538, the path of CVBS output is like:
	 * VOP BT656 ENCODER -> CVBS BT656 DECODER -> CVBS ENCODER -> CVBS VDAC
	 * The vop2 dclk should be four times crtc_clock for CVBS sampling clock needs.
	 */
	if ((vop2->version == VOP_VERSION_RK3528 || vop2->version == VOP_VERSION_RK3538) &&
	    vcstate->output_if & VOP_OUTPUT_IF_BT656)
		adj_mode->crtc_clock *= 4;

	if (vcstate->output_if & VOP_OUTPUT_IF_RGB)
		adj_mode->crtc_clock *= rockchip_drm_get_cycles_per_pixel(vcstate->bus_format) *
					(vp->mcu_timing.mcu_pix_total + 1);

	drm_connector_list_iter_begin(crtc->dev, &conn_iter);
	drm_for_each_connector_iter(connector, &conn_iter) {
		if ((new_crtc_state->connector_mask & drm_connector_mask(connector)) &&
		    ((connector->connector_type == DRM_MODE_CONNECTOR_DisplayPort) ||
		     (connector->connector_type == DRM_MODE_CONNECTOR_HDMIA))) {
			drm_connector_list_iter_end(&conn_iter);
			return true;
		}
	}
	drm_connector_list_iter_end(&conn_iter);

	if (adj_mode->crtc_clock <= VOP2_MAX_DCLK_RATE) {
		adj_mode->crtc_clock =
			rockchip_drm_dclk_round_rate(vop2->version,
						     vp->dclk_parent ? clk_get_parent(vp->dclk) :
						     vp->dclk, adj_mode->crtc_clock * 1000);
		adj_mode->crtc_clock = DIV_ROUND_UP(adj_mode->crtc_clock, 1000);
	}
	return true;
}

static void vop2_dither_setup(struct rockchip_crtc_state *vcstate, struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	bool pre_dither_down_en = false;

	if (vp->bypass_mode)
		return;

	switch (vcstate->bus_format) {
	case MEDIA_BUS_FMT_RGB565_1X16:
		VOP_MODULE_SET(vop2, vp, dither_down_en, 1);
		VOP_MODULE_SET(vop2, vp, dither_down_mode, RGB888_TO_RGB565);
		pre_dither_down_en = true;
		break;
	case MEDIA_BUS_FMT_RGB666_1X18:
	case MEDIA_BUS_FMT_RGB666_1X24_CPADHI:
	case MEDIA_BUS_FMT_RGB666_1X7X3_SPWG:
		VOP_MODULE_SET(vop2, vp, dither_down_en, 1);
		VOP_MODULE_SET(vop2, vp, dither_down_mode, RGB888_TO_RGB666);
		pre_dither_down_en = true;
		break;
	case MEDIA_BUS_FMT_YUYV8_1X16:
	case MEDIA_BUS_FMT_YUV8_1X24:
	case MEDIA_BUS_FMT_UYYVYY8_0_5X24:
		VOP_MODULE_SET(vop2, vp, dither_down_en, 0);
		pre_dither_down_en = true;
		break;
	case MEDIA_BUS_FMT_YUYV10_1X20:
	case MEDIA_BUS_FMT_YUV10_1X30:
	case MEDIA_BUS_FMT_UYYVYY10_0_5X30:
	case MEDIA_BUS_FMT_RGB101010_1X30:
		VOP_MODULE_SET(vop2, vp, dither_down_en, 0);
		pre_dither_down_en = false;
		break;
	case MEDIA_BUS_FMT_RGB888_3X8:
	case MEDIA_BUS_FMT_RGB888_DUMMY_4X8:
	case MEDIA_BUS_FMT_RGB888_1X24:
	case MEDIA_BUS_FMT_RGB888_1X7X4_SPWG:
	case MEDIA_BUS_FMT_RGB888_1X7X4_JEIDA:
	default:
		VOP_MODULE_SET(vop2, vp, dither_down_en, 0);
		pre_dither_down_en = true;
		break;
	}

	if (is_yuv_output(vcstate->bus_format) && ((vp_data->feature & VOP_FEATURE_POST_FRC_V2) == 0))
		pre_dither_down_en = false;

	if (vp_data->feature & VOP_FEATURE_POST_FRC_V2 && pre_dither_down_en) {
		VOP_MODULE_SET(vop2, vp, dither_frc_0, 0x00000000);
		VOP_MODULE_SET(vop2, vp, dither_frc_1, 0x01000100);
		VOP_MODULE_SET(vop2, vp, dither_frc_2, 0x04030100);

		VOP_MODULE_SET(vop2, vp, pre_dither_down_en, 0);
		VOP_MODULE_SET(vop2, vp, dither_down_en, 1);/* enable frc2.0 do 10->8 */
		VOP_MODULE_SET(vop2, vp, dither_down_sel, DITHER_DOWN_FRC);
	} else {
		VOP_MODULE_SET(vop2, vp, pre_dither_down_en, pre_dither_down_en);
		VOP_MODULE_SET(vop2, vp, dither_down_sel, DITHER_DOWN_ALLEGRO);
	}

	/* If dither down enabled will lead to crc value dynamic changed */
	if (crtc->crc.opened) {
		VOP_MODULE_SET(vop2, vp, dither_down_en, 0);
		VOP_MODULE_SET(vop2, vp, pre_dither_down_en, 0);
	}
}

static bool post_sharp_enabled(struct drm_crtc *crtc);

static void vop2_post_config(struct drm_crtc *crtc, bool post_r2y)
{
	struct rockchip_crtc_state *vcstate =
			to_rockchip_crtc_state(crtc->state);
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	struct drm_display_mode *mode = &crtc->state->adjusted_mode;
	u16 vtotal = mode->crtc_vtotal;
	u16 hdisplay = mode->crtc_hdisplay;
	u16 hact_st = mode->crtc_htotal - mode->crtc_hsync_start;
	u16 vdisplay = mode->crtc_vdisplay;
	u16 vact_st = mode->crtc_vtotal - mode->crtc_vsync_start;
	u16 hsize = hdisplay * (vcstate->left_margin + vcstate->right_margin) / 200;
	u16 vsize = vdisplay * (vcstate->top_margin + vcstate->bottom_margin) / 200;
	u16 hact_end, vact_end;
	u32 val;

	if (vp->bypass_mode) {
		vcstate->left_margin = 100;
		vcstate->right_margin = 100;
		vcstate->top_margin = 100;
		vcstate->bottom_margin = 100;
		hsize = hdisplay;
		vsize = vdisplay;
	}

	if (mode->flags & DRM_MODE_FLAG_INTERLACE)
		vsize = rounddown(vsize, 2);
	hsize = rounddown(hsize, 2);
	hact_st += hdisplay * (100 - vcstate->left_margin) / 200;
	hact_end = hact_st + hsize;
	val = hact_st << 16;
	val |= hact_end;
	VOP_MODULE_SET(vop2, vp, hpost_st_end, val);
	vact_st += vdisplay * (100 - vcstate->top_margin) / 200;
	vact_end = vact_st + vsize;
	val = vact_st << 16;
	val |= vact_end;
	VOP_MODULE_SET(vop2, vp, vpost_st_end, val);
	val = scl_cal_scale2(vdisplay, vsize) << 16;
	val |= scl_cal_scale2(hdisplay, hsize);
	VOP_MODULE_SET(vop2, vp, post_scl_factor, val);

#define POST_HORIZONTAL_SCALEDOWN_EN(x)		((x) << 0)
#define POST_VERTICAL_SCALEDOWN_EN(x)		((x) << 1)
	VOP_MODULE_SET(vop2, vp, post_scl_ctrl,
		       POST_HORIZONTAL_SCALEDOWN_EN(hdisplay != hsize) |
		       POST_VERTICAL_SCALEDOWN_EN(vdisplay != vsize));
	if (mode->flags & DRM_MODE_FLAG_INTERLACE) {
		u16 vact_st_f1 = vtotal + vact_st + 1;
		u16 vact_end_f1 = vact_st_f1 + vsize;

		val = vact_st_f1 << 16 | vact_end_f1;
		VOP_MODULE_SET(vop2, vp, vpost_st_end_f1, val);
	}

	/*
	 * The platform supported ACM:
	 *   RK3528/RK3576:
	 *     overlay-> post scale -> CSC_R2Y -> ACM -> CSC_Y2R
	 *
	 *   From RK3572/RK3538:
	 *     overlay-> CSC_R2Y -> post scale -> ACM -> CSC_Y2R
	 *
	 * The platform support BCSH:
	 *   overlay-> CSC_R2Y -> BCSH -> CSC_Y2R -> post sclae
	 */
	if ((vp_data->feature & VOP_FEATURE_POST_ACM) && !vp->mcu_timing.mcu_pix_total) {
		if (vop2->version <= VOP_VERSION_RK3576) {
			/*
			 * yuv_overlay is stale at the enable site (the tail
			 * runs enables before commit_planes): the decision
			 * is passed in per call site.
			 */
			VOP_MODULE_SET(vop2, vp, post_dsp_out_r2y, post_r2y);
		} else {
			if (vcstate->post_y2r_en || vcstate->acm_en ||
			    is_yuv_output(vcstate->bus_format))
				VOP_MODULE_SET(vop2, vp, post_dsp_out_r2y, 1);
			else
				VOP_MODULE_SET(vop2, vp, post_dsp_out_r2y, 0);
		}
	} else {
		VOP_MODULE_SET(vop2, vp, post_dsp_out_r2y, is_yuv_output(vcstate->bus_format));
	}
}

/*
 * if adjusted mode update, return true, else return false
 */
static bool vop2_crtc_mode_update(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct drm_display_mode *adjusted_mode = &crtc->state->adjusted_mode;
	u16 hsync_len = adjusted_mode->crtc_hsync_end -
				adjusted_mode->crtc_hsync_start;
	u16 hdisplay = adjusted_mode->crtc_hdisplay;
	u16 htotal = adjusted_mode->crtc_htotal;
	u16 hact_st = adjusted_mode->crtc_htotal -
				adjusted_mode->crtc_hsync_start;
	u16 hact_end = hact_st + hdisplay;
	u16 vdisplay = adjusted_mode->crtc_vdisplay;
	u16 vtotal = adjusted_mode->crtc_vtotal;
	u16 vsync_len = adjusted_mode->crtc_vsync_end -
				adjusted_mode->crtc_vsync_start;
	u16 vact_st = adjusted_mode->crtc_vtotal -
				adjusted_mode->crtc_vsync_start;
	u16 vact_end = vact_st + vdisplay;
	u32 htotal_sync = htotal << 16 | hsync_len;
	u32 hactive_st_end = hact_st << 16 | hact_end;
	u32 vactive_st_end = vact_st << 16 | vact_end;
	u32 crtc_clock = adjusted_mode->crtc_clock * 100;

	if (htotal_sync != VOP_MODULE_GET(vop2, vp, htotal_pw) ||
	    hactive_st_end != VOP_MODULE_GET(vop2, vp, hact_st_end) ||
	    vtotal != VOP_MODULE_GET(vop2, vp, dsp_vtotal) ||
	    vsync_len != VOP_MODULE_GET(vop2, vp, dsp_vs_end) ||
	    vactive_st_end != VOP_MODULE_GET(vop2, vp, vact_st_end) ||
	    crtc_clock != clk_get_rate(vp->dclk))
		return true;

	return false;
}

static int vop2_cru_set_rate(struct vop2_clk *if_pixclk, struct vop2_clk *if_dclk)
{
	int ret = 0;

	if (if_pixclk) {
		ret =  clk_set_rate(if_pixclk->hw.clk, if_pixclk->rate);
		if (ret < 0) {
			DRM_DEV_ERROR(if_pixclk->vop2->dev, "set %s to %ld failed: %d\n",
				      clk_hw_get_name(&if_pixclk->hw), if_pixclk->rate, ret);
			return ret;
		}
	}

	if (if_dclk) {
		ret = clk_set_rate(if_dclk->hw.clk, if_dclk->rate);
		if (ret < 0)
			DRM_DEV_ERROR(if_dclk->vop2->dev, "set %s to %ld failed %d\n",
				      clk_hw_get_name(&if_dclk->hw), if_dclk->rate, ret);
	}

	return ret;
}

static int vop2_set_dsc_clk(struct drm_crtc *crtc, u8 dsc_id)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_dsc_data *dsc_data = &vop2_data->dsc[dsc_id];
	struct vop2_clk *dsc_txp_clk, *dsc_pxl_clk, *dsc_cds_clk, *dsc_txp_clk_parent;
	char clk_name[32];
	int ret = 0;

	/* set clk parent */
	snprintf(clk_name, sizeof(clk_name), "dclk%d", vp->id);
	dsc_txp_clk = vop2_clk_get(vop2, dsc_data->dsc_txp_clk_src_name);
	dsc_txp_clk_parent = vop2_clk_get(vop2, clk_name);
	if (!dsc_txp_clk || !dsc_txp_clk_parent) {
		DRM_DEV_ERROR(vop2->dev, "failed to get dsc clk\n");
		return -ENODEV;
	}
	ret = clk_set_parent(dsc_txp_clk->hw.clk, dsc_txp_clk_parent->hw.clk);
	if (ret < 0) {
		DRM_DEV_ERROR(vop2->dev, "failed to set parent(%s) for %s: %d\n",
			      __clk_get_name(dsc_txp_clk_parent->hw.clk),
			      __clk_get_name(dsc_txp_clk->hw.clk), ret);
		return ret;
	}

	/* set dsc txp clk rate */
	clk_set_rate(dsc_txp_clk->hw.clk, vcstate->dsc_txp_clk_rate);

	/* set dsc pxl clk rate */
	dsc_pxl_clk = vop2_clk_get(vop2, dsc_data->dsc_pxl_clk_name);
	if (!dsc_pxl_clk) {
		DRM_DEV_ERROR(vop2->dev, "failed to get dsc_pxl_clk\n");
		return -ENODEV;
	}
	clk_set_rate(dsc_pxl_clk->hw.clk, vcstate->dsc_pxl_clk_rate);

	/* set dsc cds clk rate */
	dsc_cds_clk = vop2_clk_get(vop2, dsc_data->dsc_cds_clk_name);
	if (!dsc_cds_clk) {
		DRM_DEV_ERROR(vop2->dev, "failed to get dsc_cds_clk\n");
		return -ENODEV;
	}
	clk_set_rate(dsc_cds_clk->hw.clk, vcstate->dsc_cds_clk_rate);

	return 0;
}

static int vop2_calc_if_clk(struct drm_crtc *crtc, const struct vop2_connector_if_data *if_data,
			    struct vop2_clk *if_pixclk, struct vop2_clk *if_dclk, int conn_id)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct drm_display_mode *adjusted_mode = &crtc->state->adjusted_mode;
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	u64 v_pixclk = adjusted_mode->crtc_clock * 1000LL; /* video timing pixclk */
	unsigned long dclk_core_rate, dclk_out_rate = 0;
	/*conn_dclk = conn_pixclk or conn_dclk = conn_pixclk / 2 */
	u64 hdmi_edp_pixclk, hdmi_edp_dclk, mipi_pixclk;
	char dclk_core_div_shift = 2;
	char K = 1;
	char clk_name[32];
	struct vop2_clk *dclk_core, *dclk_out, *dclk;
	int ret;
	bool dsc_txp_clk_is_biggest = false;
	u8 dsc_id = conn_id & (VOP_OUTPUT_IF_MIPI0 | VOP_OUTPUT_IF_HDMI0) ? 0 : 1;

	dclk_core_div_shift = if_data->post_proc_div_shift;
	dclk_core_rate = v_pixclk >> dclk_core_div_shift;

	if (!if_dclk && (output_if_is_hdmi(conn_id) || output_if_is_edp(conn_id)))
		return -EINVAL;
	if ((vcstate->output_flags & ROCKCHIP_OUTPUT_DUAL_CHANNEL_LEFT_RIGHT_MODE) &&
	    (vcstate->output_mode == ROCKCHIP_OUT_MODE_YUV420)) {
		DRM_DEV_ERROR(vop2->dev, "Dual channel and YUV420 can't work together\n");
		return -EINVAL;
	}

	if ((vcstate->output_flags & ROCKCHIP_OUTPUT_DUAL_CHANNEL_LEFT_RIGHT_MODE) ||
	    (vcstate->output_mode == ROCKCHIP_OUT_MODE_YUV420))
		K = 2;

	if (output_if_is_hdmi(conn_id)) {
		if (vcstate->dsc_enable) {
			hdmi_edp_pixclk = vcstate->dsc_cds_clk_rate << 1;
			hdmi_edp_dclk = vcstate->dsc_cds_clk_rate;
			/*
			 * For HDMI DSC mode, the dclk_out_rate should be the same
			 * as dclk_core_rate.
			 */
			dclk_out_rate = dclk_core_rate;
		} else {
			hdmi_edp_pixclk = (dclk_core_rate << 1) / K;
			hdmi_edp_dclk = dclk_core_rate / K;
		}

		if_pixclk->rate = hdmi_edp_pixclk;
		if_dclk->rate = hdmi_edp_dclk;
	} else if (output_if_is_edp(conn_id)) {
		hdmi_edp_pixclk = v_pixclk;
		do_div(hdmi_edp_pixclk, K);
		hdmi_edp_dclk = hdmi_edp_pixclk;

		if_pixclk->rate = hdmi_edp_pixclk;
		if_dclk->rate = hdmi_edp_dclk;
	} else if (output_if_is_dp(conn_id)) {
		dclk_out_rate = v_pixclk >> 2;
		dclk_out_rate = dclk_out_rate / K;
		if_pixclk->rate = dclk_out_rate;
	} else if (output_if_is_mipi(conn_id)) {
		if (vcstate->dsc_enable)
			/* dsc output is 96bit, dsi input is 192 bit */
			mipi_pixclk = vcstate->dsc_cds_clk_rate >> 1;
		else
			mipi_pixclk = dclk_core_rate / K;

		dclk_out_rate = dclk_core_rate / K;
		if_pixclk->rate = mipi_pixclk;
	} else if (output_if_is_dpi(conn_id)) {
		if_pixclk->rate = v_pixclk;
	}

	/*
	 * RGB/eDP/HDMI: if_pixclk >= dclk_core
	 * DP: dp_pixclk = dclk_out <= dclk_core
	 * DSI: mipi_pixclk <= dclk_out <= dclk_core
	 *
	 */
	snprintf(clk_name, sizeof(clk_name), "dclk_core%d", vp->id);
	dclk_core = vop2_clk_get(vop2, clk_name);

	snprintf(clk_name, sizeof(clk_name), "dclk_out%d", vp->id);
	dclk_out = vop2_clk_get(vop2, clk_name);

	/*
	 * HDMI use 1:1 dclk for rgb/yuv444, 1:2 for yuv420 when
	 * pixclk <= 600
	 * We want use HDMI PHY clk as dclk source for DP/HDMI.
	 * The max freq of HDMI PHY CLK is 600 MHZ.
	 * When used for HDMI, the input freq and v_pixclk must
	 * keep 1:1 for rgb/yuv444, 1:2 for yuv420
	 */
	if (output_if_is_hdmi(conn_id) || output_if_is_dp(conn_id) || output_if_is_mipi(conn_id)) {
		snprintf(clk_name, sizeof(clk_name), "dclk%d", vp->id);
		dclk = vop2_clk_get(vop2, clk_name);
		if (v_pixclk <= (VOP2_MAX_DCLK_RATE * 1000)) {
			if (vcstate->output_mode == ROCKCHIP_OUT_MODE_YUV420 ||
			    (vcstate->output_flags & ROCKCHIP_OUTPUT_DUAL_CHANNEL_LEFT_RIGHT_MODE))
				v_pixclk = v_pixclk >> 1;
		} else {
			v_pixclk = v_pixclk >> 2;
		}
		clk_set_rate(dclk->hw.clk, v_pixclk);
	}

	if (vcstate->dsc_enable) {
		if ((vcstate->dsc_txp_clk_rate >= dclk_core_rate) &&
		    (vcstate->dsc_txp_clk_rate >= if_pixclk->rate)) {
			dsc_txp_clk_is_biggest = true;
			if (vcstate->output_flags & ROCKCHIP_OUTPUT_DUAL_CHANNEL_LEFT_RIGHT_MODE) {
				vop2_set_dsc_clk(crtc, 0);
				vop2_set_dsc_clk(crtc, 1);
			} else {
				vop2_set_dsc_clk(crtc, dsc_id);
			}
		}
	}

	/*
	 * For RK3588, dclk_out is designed for DP, MIPI(both DSC and non-DSC mode)
	 * and HDMI in DSC mode.
	 */
	if (dclk_core_rate > if_pixclk->rate) {
		clk_set_rate(dclk_core->hw.clk, dclk_core_rate);
		if (output_if_is_mipi(conn_id) ||
		    (output_if_is_hdmi(conn_id) && vcstate->dsc_enable))
			clk_set_rate(dclk_out->hw.clk, dclk_out_rate);
		ret = vop2_cru_set_rate(if_pixclk, if_dclk);
	} else {
		if (output_if_is_mipi(conn_id) ||
		    (output_if_is_hdmi(conn_id) && vcstate->dsc_enable))
			clk_set_rate(dclk_out->hw.clk, dclk_out_rate);
		ret = vop2_cru_set_rate(if_pixclk, if_dclk);
		clk_set_rate(dclk_core->hw.clk, dclk_core_rate);
	}

	if (!dsc_txp_clk_is_biggest && vcstate->dsc_enable) {
		if (vcstate->output_flags & ROCKCHIP_OUTPUT_DUAL_CHANNEL_LEFT_RIGHT_MODE) {
			vop2_set_dsc_clk(crtc, 0);
			vop2_set_dsc_clk(crtc, 1);
		} else {
			vop2_set_dsc_clk(crtc, dsc_id);
		}
	}

	return ret;
}

static int vop2_calc_dsc_clk(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct vop2 *vop2 = vp->vop2;
	struct drm_display_mode *adjusted_mode = &crtc->state->adjusted_mode;
	u64 v_pixclk = adjusted_mode->crtc_clock * 1000LL; /* video timing pixclk */
	u8 k = 1;

	if (!vop2->data->nr_dscs) {
		DRM_WARN("Unsupported DSC\n");

		return 0;
	}

	if (vcstate->output_flags & ROCKCHIP_OUTPUT_DUAL_CHANNEL_LEFT_RIGHT_MODE)
		k = 2;

	vcstate->dsc_txp_clk_rate = v_pixclk;
	do_div(vcstate->dsc_txp_clk_rate, (vcstate->dsc_pixel_num * k));

	vcstate->dsc_pxl_clk_rate = v_pixclk;
	do_div(vcstate->dsc_pxl_clk_rate, (vcstate->dsc_slice_num * k));

	/* dsc_cds = crtc_clock / (cds_dat_width / bits_per_pixel)
	 * cds_dat_width = 96;
	 * bits_per_pixel = [8-12];
	 * As cds clk is div from txp clk and only support 1/2/4 div,
	 * so when txp_clk is equal to v_pixclk, we set dsc_cds = crtc_clock / 4,
	 * otherwise dsc_cds = crtc_clock / 8;
	 */
	vcstate->dsc_cds_clk_rate = v_pixclk;
	do_div(vcstate->dsc_cds_clk_rate, (vcstate->dsc_txp_clk_rate == v_pixclk ? 4 : 8));

	return 0;
}

static int rk3576_calc_cru_cfg(struct drm_crtc *crtc, int conn_id)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct drm_display_mode *adjusted_mode = &crtc->state->adjusted_mode;
	u8 port_pix_rate = vop2->data->vp[vp->id].pixel_rate;
	bool split_mode = !!(vcstate->output_flags & ROCKCHIP_OUTPUT_DUAL_CHANNEL_LEFT_RIGHT_MODE);
	bool post_dclk_core_sel = 0, pix_half_rate = 0, post_dclk_out_sel = 0;
	bool interface_dclk_sel, interface_pix_clk_sel = 0;
	bool double_pixel = adjusted_mode->flags & DRM_MODE_FLAG_DBLCLK || vcstate->output_if & VOP_OUTPUT_IF_BT656;
	unsigned long dclk_in_rate, dclk_core_rate;

	if ((vcstate->output_mode == ROCKCHIP_OUT_MODE_YUV420 ||
	    adjusted_mode->crtc_clock > VOP2_MAX_DCLK_RATE ||
	    (vp->id == 0 && split_mode)) && vop2->version == VOP_VERSION_RK3576)
		vp->dclk_div = 2;/* div2 */
	else
		vp->dclk_div = 1;/* no div */
	dclk_in_rate = adjusted_mode->crtc_clock / vp->dclk_div;

	if (double_pixel)
		dclk_core_rate = adjusted_mode->crtc_clock / 2;
	else
		dclk_core_rate = adjusted_mode->crtc_clock / port_pix_rate;

	post_dclk_core_sel = dclk_in_rate > dclk_core_rate ? 1 : 0;/* 0: no div, 1: div2 */

	if (split_mode || (vcstate->output_mode == ROCKCHIP_OUT_MODE_YUV420)) {
		pix_half_rate = 1;
		post_dclk_out_sel = 1;
	}

	if (conn_id & VOP_OUTPUT_IF_RGB) {
		interface_dclk_sel = pix_half_rate == 1 ? 1 : 0;
		/* RGB interface_pix_clk_sel will auto config according to rgb_en/bt1120_en/bt656_en */
	} else if (conn_id & VOP_OUTPUT_IF_eDP0) {
		interface_dclk_sel = pix_half_rate == 1 ? 1 : 0;
		interface_pix_clk_sel = port_pix_rate == 2 ? 1 : 0;
	} else if (conn_id & VOP_OUTPUT_IF_HDMI0) {
		if (vop2->version != VOP_VERSION_RK3576) {
			if (double_pixel)
				pix_half_rate = 1;
		}

		interface_dclk_sel = pix_half_rate == 1 ? 1 : 0;
		interface_pix_clk_sel = port_pix_rate == 1 ? 1 : 0;
	} else {
		interface_dclk_sel = pix_half_rate == 1 ? 1 : 0;
		interface_pix_clk_sel = port_pix_rate == 1 ? 1 : 0;
	}

	VOP_MODULE_SET(vop2, vp, core_dclk_div, post_dclk_core_sel);/* dclk_core */
	VOP_MODULE_SET(vop2, vp, dclk_div2, post_dclk_out_sel);/* dclk_out */

	if (output_if_is_dpi(conn_id))
		VOP_CTRL_SET(vop2, rgb_dclk_sel, interface_dclk_sel);/* 0: dclk_core, 1: dclk_out */

	if (conn_id & VOP_OUTPUT_IF_MIPI0) {
		VOP_CTRL_SET(vop2, mipi0_dclk_sel, interface_dclk_sel);
		VOP_CTRL_SET(vop2, mipi0_pixclk_div, interface_pix_clk_sel);/* 0: div2, 1: div4 */
	}

	if (conn_id & VOP_OUTPUT_IF_eDP0) {
		VOP_CTRL_SET(vop2, edp0_dclk_sel, interface_dclk_sel);
		VOP_CTRL_SET(vop2, edp0_pixclk_div, interface_pix_clk_sel);/* 0: dclk, 1: port0_dclk */
	}

	if (conn_id & VOP_OUTPUT_IF_HDMI0) {
		VOP_CTRL_SET(vop2, hdmi0_dclk_sel, interface_dclk_sel);
		VOP_CTRL_SET(vop2, hdmi0_pixclk_div, interface_pix_clk_sel);/* 0: div2, 1: div4 */
	}

	if (conn_id & VOP_OUTPUT_IF_DP0) {
		VOP_CTRL_SET(vop2, dp0_dclk_sel, interface_dclk_sel);
		VOP_CTRL_SET(vop2, dp0_pixclk_div, interface_pix_clk_sel);/* 0: no div, 1: div2 */
	}

	if (conn_id & VOP_OUTPUT_IF_DP1) {
		VOP_CTRL_SET(vop2, dp1_dclk_sel, interface_dclk_sel);
		VOP_CTRL_SET(vop2, dp1_pixclk_div, interface_pix_clk_sel);/* 0: no div, 1: div2 */
	}

	if (conn_id & VOP_OUTPUT_IF_DP2) {
		VOP_CTRL_SET(vop2, dp2_dclk_sel, interface_dclk_sel);
		VOP_CTRL_SET(vop2, dp2_pixclk_div, interface_pix_clk_sel);/* 0: no div, 1: div2 */
	}

	return 0;
}

static int vop2_calc_cru_cfg(struct drm_crtc *crtc, int conn_id,
			     struct vop2_clk **if_pixclk, struct vop2_clk **if_dclk)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct drm_display_mode *adjusted_mode = &crtc->state->adjusted_mode;
	const struct vop2_connector_if_data *if_data;
	struct vop2_clk *if_clk_src, *if_clk_parent;
	char clk_name[32];
	int ret;

	if (vop2->version == VOP_VERSION_RK3528 ||
	    vop2->version == VOP_VERSION_RK3562 ||
	    vop2->version == VOP_VERSION_RK3568) {
		if (adjusted_mode->flags & DRM_MODE_FLAG_DBLCLK || vcstate->output_if & VOP_OUTPUT_IF_BT656)
			VOP_MODULE_SET(vop2, vp, core_dclk_div, 1);
		else
			VOP_MODULE_SET(vop2, vp, core_dclk_div, 0);

		if (vcstate->output_mode == ROCKCHIP_OUT_MODE_YUV420) {
			VOP_MODULE_SET(vop2, vp, dclk_div2, 1);
			VOP_MODULE_SET(vop2, vp, dclk_div2_phase_lock, 1);
		} else {
			VOP_MODULE_SET(vop2, vp, dclk_div2, 0);
			VOP_MODULE_SET(vop2, vp, dclk_div2_phase_lock, 0);
		}

		return 0;
	} else if (vop2->version == VOP_VERSION_RK3538 ||
		   vop2->version == VOP_VERSION_RK3572 ||
		   vop2->version == VOP_VERSION_RK3576) {
		rk3576_calc_cru_cfg(crtc, conn_id);

		return 0;
	}

	if_data = vop2_find_connector_if_data(vop2, conn_id);
	if_clk_src = vop2_clk_get(vop2, if_data->clk_src_name);
	snprintf(clk_name, sizeof(clk_name), "%s%d", if_data->clk_parent_name, vp->id);
	if_clk_parent = vop2_clk_get(vop2, clk_name);
	*if_pixclk = vop2_clk_get(vop2, if_data->pixclk_name);
	*if_dclk = vop2_clk_get(vop2, if_data->dclk_name);
	if (!(*if_pixclk) || !if_clk_parent) {
		DRM_DEV_ERROR(vop2->dev, "failed to get connector interface clk\n");
		return -ENODEV;
	}

	ret = clk_set_parent(if_clk_src->hw.clk, if_clk_parent->hw.clk);
	if (ret < 0) {
		DRM_DEV_ERROR(vop2->dev, "failed to set parent(%s) for %s: %d\n",
			      __clk_get_name(if_clk_parent->hw.clk),
			      __clk_get_name(if_clk_src->hw.clk), ret);
		return ret;
	}

	/* HDMI and eDP use independent if_pixclk and if_dclk, and others if_pixclk = if_dclk */
	if (output_if_is_hdmi(conn_id) || output_if_is_edp(conn_id))
		ret = vop2_calc_if_clk(crtc, if_data, *if_pixclk, *if_dclk, conn_id);
	else
		ret = vop2_calc_if_clk(crtc, if_data, *if_pixclk, NULL, conn_id);

	return ret;
}

static void vop2_crtc_load_pps(struct drm_crtc *crtc, u8 dsc_id)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);

	struct drm_dsc_picture_parameter_set *pps = &vcstate->pps;
	struct drm_dsc_picture_parameter_set config_pps;
	int i = 0;
	u32 *pps_val = (u32 *)&config_pps;
	u32 offset;
	struct vop2_dsc *dsc;

	dsc = &vop2->dscs[dsc_id];
	offset = dsc->regs->dsc_pps0_3.offset;

	memcpy(&config_pps, pps, sizeof(config_pps));

	if ((config_pps.pps_3 & 0xf) > dsc->max_linebuf_depth) {
		config_pps.pps_3 &= 0xf0;
		config_pps.pps_3 |= dsc->max_linebuf_depth;
		DRM_WARN("DSC%d max_linebuf_depth is: %d, current set value is: %d\n",
			 dsc_id, dsc->max_linebuf_depth, config_pps.pps_3 & 0xf);
	}

	for (i = 0; i < DSC_NUM_BUF_RANGES; i++) {
		config_pps.rc_range_parameters[i] =
			(pps->rc_range_parameters[i] >> 3 & 0x1f) |
			((pps->rc_range_parameters[i] >> 14 & 0x3) << 5) |
			((pps->rc_range_parameters[i] >> 0 & 0x7) << 7) |
			((pps->rc_range_parameters[i] >> 8 & 0x3f) << 10);
	}

	for (i = 0; i < ROCKCHIP_DSC_PPS_SIZE_BYTE / 4; i++)
		vop2_writel(vop2, offset + i * 4, *pps_val++);
}

static void vop2_crtc_enable_dsc(struct drm_crtc *crtc, struct drm_crtc_state *old_state, u8 dsc_id)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct drm_display_mode *adjusted_mode = &crtc->state->adjusted_mode;
	struct rockchip_dsc_sink_cap *dsc_sink_cap = &vcstate->dsc_sink_cap;
	u16 hsync_len = adjusted_mode->crtc_hsync_end - adjusted_mode->crtc_hsync_start;
	u16 hdisplay = adjusted_mode->crtc_hdisplay;
	u16 htotal = adjusted_mode->crtc_htotal;
	u16 hact_st = adjusted_mode->crtc_htotal - adjusted_mode->crtc_hsync_start;
	u16 vdisplay = adjusted_mode->crtc_vdisplay;
	u16 vtotal = adjusted_mode->crtc_vtotal;
	u16 vsync_len = adjusted_mode->crtc_vsync_end - adjusted_mode->crtc_vsync_start;
	u16 vact_st = adjusted_mode->crtc_vtotal - adjusted_mode->crtc_vsync_start;
	u16 vact_end = vact_st + vdisplay;
	u8 dsc_interface_mode = 0;
	struct vop2_dsc *dsc;
	struct vop2_clk *dsc_cds_clk, *dsc_pxl_clk, *dsc_txp_clk;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_dsc_data *dsc_data = &vop2_data->dsc[dsc_id];
	bool mipi_ds_mode = false;
	uint32_t *reg_base = vop2->base_res.regs;
	u32 offset = 0;

	if (!vop2->data->nr_dscs) {
		DRM_WARN("Unsupported DSC\n");

		return;
	}

	if (vcstate->dsc_slice_num > dsc_data->max_slice_num)
		DRM_ERROR("DSC%d supported max slice is: %d, current is: %d\n",
			  dsc_data->id, dsc_data->max_slice_num, vcstate->dsc_slice_num);

	dsc = &vop2->dscs[dsc_id];
	if (dsc->pd) {
		dsc->pd->vp_mask = BIT(vp->id);
		vop2_power_domain_get(dsc->pd);
	}

	VOP_MODULE_SET(vop2, dsc, scan_timing_para_imd_en, 1);
	VOP_MODULE_SET(vop2, dsc, dsc_port_sel, vp->id);
	if (vcstate->output_if & (VOP_OUTPUT_IF_HDMI0 | VOP_OUTPUT_IF_HDMI1)) {
		dsc_interface_mode = VOP_DSC_IF_HDMI;
	} else {
		mipi_ds_mode = !!(vcstate->output_flags & ROCKCHIP_OUTPUT_MIPI_DS_MODE);
		if (mipi_ds_mode)
			dsc_interface_mode = VOP_DSC_IF_MIPI_DS_MODE;
		else
			dsc_interface_mode = VOP_DSC_IF_MIPI_VIDEO_MODE;
	}

	if (vcstate->output_flags & ROCKCHIP_OUTPUT_DUAL_CHANNEL_LEFT_RIGHT_MODE)
		VOP_MODULE_SET(vop2, dsc, dsc_man_mode, 0);
	else
		VOP_MODULE_SET(vop2, dsc, dsc_man_mode, 1);
	dsc_cds_clk = vop2_clk_get(vop2, dsc_data->dsc_cds_clk_name);
	dsc_pxl_clk = vop2_clk_get(vop2, dsc_data->dsc_pxl_clk_name);
	dsc_txp_clk = vop2_clk_get(vop2, dsc_data->dsc_txp_clk_name);

	VOP_MODULE_SET(vop2, dsc, dsc_interface_mode, dsc_interface_mode);
	VOP_MODULE_SET(vop2, dsc, dsc_pixel_num, vcstate->dsc_pixel_num >> 1);
	VOP_MODULE_SET(vop2, dsc, dsc_txp_clk_div, dsc_txp_clk->div_val);
	VOP_MODULE_SET(vop2, dsc, dsc_pxl_clk_div, dsc_pxl_clk->div_val);
	VOP_MODULE_SET(vop2, dsc, dsc_cds_clk_div, dsc_cds_clk->div_val);
	VOP_MODULE_SET(vop2, dsc, dsc_scan_en, !mipi_ds_mode);
	VOP_MODULE_SET(vop2, dsc, dsc_halt_en, mipi_ds_mode);

	if (!mipi_ds_mode) {
		u16 dsc_hsync, dsc_htotal, dsc_hact_st, dsc_hact_end;
		u32 target_bpp = dsc_sink_cap->target_bits_per_pixel_x16;
		u64 dsc_cds_rate = vcstate->dsc_cds_clk_rate;
		u32 v_pixclk_mhz = adjusted_mode->crtc_clock / 1000; /* video timing pixclk */
		u32 dly_num, dsc_cds_rate_mhz, val = 0;
		struct vop2_clk *dclk_core;
		char clk_name[32];
		int k = 1;

		if (vcstate->output_flags & ROCKCHIP_OUTPUT_DUAL_CHANNEL_LEFT_RIGHT_MODE)
			k = 2;

		snprintf(clk_name, sizeof(clk_name), "dclk_core%d", vp->id);
		dclk_core = vop2_clk_get(vop2, clk_name);

		if (target_bpp >> 4 < dsc->min_bits_per_pixel)
			DRM_ERROR("Unsupported bpp less than: %d\n", dsc->min_bits_per_pixel);

		/*
		 * dly_num = delay_line_num * T(one-line) / T (dsc_cds)
		 * T (one-line) = 1/v_pixclk_mhz * htotal = htotal/v_pixclk_mhz
		 * T (dsc_cds) = 1 / dsc_cds_rate_mhz
		 *
		 * HDMI:
		 * delay_line_num: according the pps initial_xmit_delay to adjust vop dsc delay
		 *                 delay_line_num = 4 - BPP / 8
		 *                                = (64 - target_bpp / 8) / 16
		 * dly_num = htotal * dsc_cds_rate_mhz / v_pixclk_mhz * (64 - target_bpp / 8) / 16;
		 *
		 * MIPI DSI[4320 and 9216 is buffer size for DSC]:
		 * DSC0:delay_line_num = 4320 * 8 / slince_num / chunk_size;
		 *	delay_line_num = delay_line_num > 5 ? 5 : delay_line_num;
		 * DSC1:delay_line_num = 9216 * 2 / slince_num / chunk_size;
		 *	delay_line_num = delay_line_num > 5 ? 5 : delay_line_num;
		 * dly_num = htotal * dsc_cds_rate_mhz / v_pixclk_mhz * delay_line_num
		 */
		do_div(dsc_cds_rate, 1000000); /* hz to Mhz */
		dsc_cds_rate_mhz = dsc_cds_rate;
		dsc_hsync = hsync_len / 2;
		if (dsc_interface_mode == VOP_DSC_IF_HDMI) {
			dly_num = htotal * dsc_cds_rate_mhz / v_pixclk_mhz * (64 - target_bpp / 8) / 16;
		} else {
			int dsc_buf_size  = dsc->id == 0 ? 4320 * 8 : 9216 * 2;
			int delay_line_num = dsc_buf_size / vcstate->dsc_slice_num / be16_to_cpu(vcstate->pps.chunk_size);

			delay_line_num = delay_line_num > 5 ? 5 : delay_line_num;
			dly_num = htotal * dsc_cds_rate_mhz / v_pixclk_mhz * delay_line_num;

			/* The dsc mipi video mode dsc_hsync minimum size is 8 pixels */
			if (dsc_hsync < 8)
				dsc_hsync = 8;
		}
		VOP_MODULE_SET(vop2, dsc, dsc_init_dly_mode, 0);
		VOP_MODULE_SET(vop2, dsc, dsc_init_dly_num, dly_num);
		/*
		 * htotal / dclk_core = dsc_htotal /cds_clk
		 *
		 * dclk_core = DCLK / (1 << dclk_core->div_val)
		 * cds_clk = txp_clk / (1 << dsc_cds_clk->div_val)
		 * txp_clk = DCLK / (1 << dsc_txp_clk->div_val)
		 *
		 * dsc_htotal = htotal * (1 << dclk_core->div_val) /
				((1 << dsc_txp_clk->div_val) * (1 << dsc_cds_clk->div_val))
		*/
		dsc_htotal = htotal * (1 << dclk_core->div_val) /
				((1 << dsc_txp_clk->div_val) * (1 << dsc_cds_clk->div_val));
		val = dsc_htotal << 16 | dsc_hsync;
		VOP_MODULE_SET(vop2, dsc, dsc_htotal_pw, val);

		dsc_hact_st = hact_st / 2;
		dsc_hact_end = (hdisplay / k * target_bpp >> 4) / 24 + dsc_hact_st;
		val = dsc_hact_end << 16 | dsc_hact_st;
		VOP_MODULE_SET(vop2, dsc, dsc_hact_st_end, val);

		VOP_MODULE_SET(vop2, dsc, dsc_vtotal, vtotal);
		VOP_MODULE_SET(vop2, dsc, dsc_vs_end, vsync_len);
		VOP_MODULE_SET(vop2, dsc, dsc_vact_st_end, vact_end << 16 | vact_st);
	}

	VOP_MODULE_SET(vop2, dsc, rst_deassert, 1);
	udelay(10);
	/* read current dsc core register and backup to regsbak */
	offset = dsc->regs->dsc_en.offset;
	vop2->regsbak[offset >> 2] = reg_base[offset >> 2];

	VOP_MODULE_SET(vop2, dsc, dsc_en, 1);
	vop2_crtc_load_pps(crtc, dsc_id);

	VOP_MODULE_SET(vop2, dsc, dsc_rbit, 1);
	VOP_MODULE_SET(vop2, dsc, dsc_rbyt, 0);
	VOP_MODULE_SET(vop2, dsc, dsc_flal, 1);
	VOP_MODULE_SET(vop2, dsc, dsc_mer, 1);
	VOP_MODULE_SET(vop2, dsc, dsc_epb, 0);
	VOP_MODULE_SET(vop2, dsc, dsc_epl, 1);
	VOP_MODULE_SET(vop2, dsc, dsc_nslc, ilog2(vcstate->dsc_slice_num));
	VOP_MODULE_SET(vop2, dsc, dsc_sbo, 1);
	VOP_MODULE_SET(vop2, dsc, dsc_ifep, dsc_sink_cap->version_minor == 2 ? 1 : 0);
	VOP_MODULE_SET(vop2, dsc, dsc_pps_upd, 1);

	DRM_DEV_INFO(vop2->dev, "DSC%d: txp:%lld div:%d, pxl:%lld div:%d, dsc:%lld div:%d\n",
		     dsc->id,
		     vcstate->dsc_txp_clk_rate, dsc_txp_clk->div_val,
		     vcstate->dsc_pxl_clk_rate, dsc_pxl_clk->div_val,
		     vcstate->dsc_cds_clk_rate, dsc_cds_clk->div_val);

	dsc->attach_vp_id = vp->id;
	dsc->enabled = true;
}

static inline bool vop2_mark_as_left_panel(struct rockchip_crtc_state *vcstate, u32 output_if)
{
	return vcstate->output_if_left_panel & output_if;
}

static void vop2_setup_dual_channel_if(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];

	/*
	 * RK3576 VOP split and post-scaler use the same line buffer.
	 * If enable split, post-scaler must be disabled.
	 */
	if (vop2->version == VOP_VERSION_RK3576) {
		DRM_ERROR("split is enabled, post-scaler shouldn't be set\n");
		vcstate->left_margin = 100;
		vcstate->right_margin = 100;
		vcstate->top_margin = 100;
		vcstate->bottom_margin = 100;
	}

	/*
	 * VOP split and sharp use the same line buffer. If enable
	 * split, sharp must be disabled completely.
	 */
	if (vp_data->feature & VOP_FEATURE_POST_SHARP)
		writel(0, vop2->sharp_res.regs);

	if (output_if_is_lvds(vcstate->output_if) &&
	    (vcstate->output_flags & ROCKCHIP_OUTPUT_DUAL_CHANNEL_ODD_EVEN_MODE)) {
		VOP_CTRL_SET(vop2, lvds_dual_en, 1);
		VOP_CTRL_SET(vop2, lvds_dual_mode, 0);
		if (vcstate->output_flags & ROCKCHIP_OUTPUT_DATA_SWAP)
			VOP_CTRL_SET(vop2, lvds_dual_channel_swap, 1);
		return;
	}

	VOP_MODULE_SET(vop2, vp, dual_channel_en, 1);
	if (vcstate->output_flags & ROCKCHIP_OUTPUT_DATA_SWAP)
		VOP_MODULE_SET(vop2, vp, dual_channel_swap, 1);

	/*
	 * For RK3588, at dual_channel/split mode, the DP1/eDP1/HDMI1/MIPI1 data
	 * only can be from data1[vp left half screen is data0, right half screen
	 * is data1].
	 * From RK3576, the connector can select from data0 or data1.
	 */
	if (vcstate->output_if & VOP_OUTPUT_IF_DP0 &&
	    !vop2_mark_as_left_panel(vcstate, VOP_OUTPUT_IF_DP0))
		VOP_CTRL_SET(vop2, dp0_data1_sel, 1);
	if (vcstate->output_if & VOP_OUTPUT_IF_eDP0 &&
	    !vop2_mark_as_left_panel(vcstate, VOP_OUTPUT_IF_eDP0))
		VOP_CTRL_SET(vop2, edp0_data1_sel, 1);
	if (vcstate->output_if & VOP_OUTPUT_IF_HDMI0 &&
	    !vop2_mark_as_left_panel(vcstate, VOP_OUTPUT_IF_HDMI0))
		VOP_CTRL_SET(vop2, hdmi0_data1_sel, 1);
	if (vcstate->output_if & VOP_OUTPUT_IF_MIPI0 &&
	    !vop2_mark_as_left_panel(vcstate, VOP_OUTPUT_IF_MIPI0))
		VOP_CTRL_SET(vop2, mipi0_data1_sel, 1);
	/* Todo for LVDS0 */
	if (vcstate->output_if & VOP_OUTPUT_IF_DP1 &&
	    !vop2_mark_as_left_panel(vcstate, VOP_OUTPUT_IF_DP1))
		VOP_CTRL_SET(vop2, dp_dual_en, 1);/* rk3588 only */
	if (vcstate->output_if & VOP_OUTPUT_IF_eDP1 &&
	    !vop2_mark_as_left_panel(vcstate, VOP_OUTPUT_IF_eDP1))
		VOP_CTRL_SET(vop2, edp_dual_en, 1);/* rk3588 only */
	if (vcstate->output_if & VOP_OUTPUT_IF_HDMI1 &&
	    !vop2_mark_as_left_panel(vcstate, VOP_OUTPUT_IF_HDMI1))
		VOP_CTRL_SET(vop2, hdmi_dual_en, 1);/* rk3588 only */
	if (vcstate->output_if & VOP_OUTPUT_IF_MIPI1 &&
	    !vop2_mark_as_left_panel(vcstate, VOP_OUTPUT_IF_MIPI1))
		VOP_CTRL_SET(vop2, mipi_dual_en, 1);/* rk3588 only */
	if (vcstate->output_if & VOP_OUTPUT_IF_LVDS1) {
		VOP_CTRL_SET(vop2, lvds_dual_en, 1);/* rk3568 only */
		VOP_CTRL_SET(vop2, lvds_dual_mode, 1);/* rk3568 only */
	}
}

/*
 * MIPI port mux on rk3588:
 * 0: Video Port2
 * 1: Video Port3
 * 3: Video Port 1(MIPI1 only)
 */
static int vop2_get_mipi_port_mux(struct vop2 *vop2, int vp_id)
{
	if (vop2->version == VOP_VERSION_RK3588) {
		if (vp_id == 1)
			return 3;
		else if (vp_id == 3)
			return 1;
		else
			return 0;
	} else {
		return vp_id;
	}
}

static u32 vop2_get_hdmi_pol(struct vop2 *vop2, u32 flags)
{
	u32 val;

	if (vop2->version == VOP_VERSION_RK3588) {
		val = (flags & DRM_MODE_FLAG_NHSYNC) ? BIT(HSYNC_POSITIVE) : 0;
		val |= (flags & DRM_MODE_FLAG_NVSYNC) ? BIT(VSYNC_POSITIVE) : 0;
	} else {
		val = (flags & DRM_MODE_FLAG_NHSYNC) ? 0 : BIT(HSYNC_POSITIVE);
		val |= (flags & DRM_MODE_FLAG_NVSYNC) ? 0 : BIT(VSYNC_POSITIVE);
	}

	return val;
}

static void vop2_post_color_swap(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	u32 output_if = vcstate->output_if;
	u32 data_swap = 0;

	if (vop2_output_uv_swap(vcstate) || vop2_output_rb_swap(vcstate))
		data_swap = DSP_RB_SWAP;

	if ((vop2->version == VOP_VERSION_RK3588 ||
	     vop2->version == VOP_VERSION_RK3576 ||
	     vop2->version == VOP_VERSION_RK3572 ||
	     vop2->version == VOP_VERSION_RK3538) &&
	    (output_if_is_hdmi(output_if) || output_if_is_dp(output_if)) &&
	    vop2_output_rg_swap(vcstate))
		data_swap |= DSP_RG_SWAP;

	VOP_MODULE_SET(vop2, vp, dsp_data_swap, data_swap);
}

/*
 * For vop3 video port0, if hdrvivid is not enable, the pipe delay time as follow:
 * win_dly + config_win_dly + layer_mix_dly + sdr2hdr_dly + hdr_mix_dly = config_bg_dly
 *
 * if hdrvivid is enable, the hdr layer's pipe delay time as follow:
 * win_dly + config_win_dly +hdrvivid_dly + hdr_mix_dly = config_bg_dly
 *
 * If hdrvivid and sdr2hdr both enable, the time arrive hdr_mix should be the same:
 * win_dly + config_win_dly0 + hdrvivid_dly = win_dly + config_win_dly1 + laer_mix_dly +
 * sdr2hdr_dly
 *
 * For vop3 video port1, the pipe delay time as follow:
 * win_dly + config_win_dly + layer_mix_dly = config_bg_dly
 *
 * Here, win_dly, layer_mix_dly, sdr2hdr_dly, hdr_mix_dly, hdrvivid_dly is the hardware
 * delay cycles. Config_win_dly and config_bg_dly is the register value that we can config.
 * Different hdr vivid mode have different hdrvivid_dly. For sdr2hdr_dly, only sdr2hdr
 * enable, it will delay, otherwise, the sdr2hdr_dly is 0.
 *
 * For default, the config_win_dly will be 0, it just user to make the pipe to arrive
 * hdr_mix at the same time.
 */
static void vop3_setup_pipe_dly(struct vop2_video_port *vp, const struct vop2_zpos *vop2_zpos)
{
	struct vop2 *vop2 = vp->vop2;
	struct drm_crtc *crtc = &vp->rockchip_crtc.crtc;
	const struct vop2_zpos *zpos;
	struct drm_plane *plane;
	struct vop2_plane_state *vpstate;
	struct vop2_win *win;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	struct drm_display_mode *adjusted_mode = &crtc->state->adjusted_mode;
	u16 hsync_len = adjusted_mode->crtc_hsync_end - adjusted_mode->crtc_hsync_start;
	u16 hdisplay = adjusted_mode->crtc_hdisplay;
	int bg_dly = 0x0;
	int dly = 0x0;
	int hdr_win_dly;
	int sdr_win_dly;
	int cgc_win_dly;
	int pre_scan_dly;
	int max_sdr_dly = 0, max_hdrvivid_dly = 0, max_cgc_dly = 0;
	int sdr2hdr_dly = 0, hdrvivid_dly = 0, cgc_dly = 0;
	int i;

	/**
	 * config bg dly, select the max delay num of hdrvivid and sdr2hdr module
	 * as the increase value of bg delay num. If hdrvivid and sdr2hdr is not
	 * work, the default bg_dly is 0x10. and the default win delay num is 0.
	 */
	hdrvivid_dly = vp->hdr_en ? vp_data->hdrvivid_dly[vp->hdrvivid_mode] : 0;
	max_hdrvivid_dly =
		vp_data->win_dly + hdrvivid_dly + vp_data->cgc_mix_dly + vp_data->hdr_mix_dly;

	if (vop2_zpos) {
		for (i = 0; i < vp->nr_layers; i++) {
			zpos = &vop2_zpos[i];
			win = vop2_find_win_by_phys_id(vop2, zpos->win_phys_id);
			plane = &win->base;
			vpstate = to_vop2_plane_state(plane->state);

			if (vpstate->cgc_en) {
				cgc_dly = vp_data->cgc_dly;
				break;
			}
		}
	}

	max_cgc_dly = vp_data->win_dly + cgc_dly + vp_data->cgc_mix_dly + vp_data->hdr_mix_dly;

	sdr2hdr_dly = vp->sdr2hdr_en ? vp_data->sdr2hdr_dly : 0;
	max_sdr_dly = vp_data->win_dly + vp_data->layer_mix_dly + sdr2hdr_dly +
		vp_data->hdr_mix_dly;

	if (max_hdrvivid_dly >= max_cgc_dly && max_hdrvivid_dly >= max_sdr_dly) {
		hdr_win_dly = 0;
		cgc_win_dly = max_hdrvivid_dly - max_cgc_dly;
		sdr_win_dly = max_hdrvivid_dly - max_sdr_dly;
		bg_dly = max_hdrvivid_dly;
	} else if (max_cgc_dly >= max_hdrvivid_dly && max_cgc_dly >= max_sdr_dly) {
		hdr_win_dly = max_cgc_dly - max_hdrvivid_dly;
		cgc_win_dly = 0;
		sdr_win_dly = max_cgc_dly - max_sdr_dly;
		bg_dly = max_cgc_dly;
	} else {
		hdr_win_dly = max_sdr_dly - max_hdrvivid_dly;
		cgc_win_dly = max_sdr_dly - max_cgc_dly;
		sdr_win_dly = 0;
		bg_dly = max_sdr_dly;
	}

	/* hdisplay must roundup as 2 pixel */
	pre_scan_dly = bg_dly + (roundup(hdisplay, 2) >> 1) - 1;
	/**
	 * pre_scan_hblank minimum value is 8, otherwise the win reset signal will
	 * lead to first line data be zero.
	 */
	pre_scan_dly = (pre_scan_dly << 16) | (hsync_len < 8 ? 8 : hsync_len);
	VOP_MODULE_SET(vop2, vp, bg_dly, bg_dly);
	VOP_MODULE_SET(vop2, vp, pre_scan_htiming, pre_scan_dly);

	/**
	 * config win dly
	 */
	if (!vop2_zpos)
		return;

	for (i = 0; i < vp->nr_layers; i++) {
		zpos = &vop2_zpos[i];
		win = vop2_find_win_by_phys_id(vop2, zpos->win_phys_id);
		plane = &win->base;
		vpstate = to_vop2_plane_state(plane->state);

		if (vpstate->cgc_en)
			dly = cgc_win_dly;
		else if (vpstate->hdr_in)
			dly = hdr_win_dly;
		else
			dly = sdr_win_dly;
		if (vop2_cluster_window(win))
			dly |= dly << 8;

		/* cursor bypass other layer mix, so need to add extra cursor dly */
		if (vop2_cursor_window(win))
			dly += vp_data->cursor_dly;

		win->dly_num = dly;
	}
}

static void vop2_crtc_setup_output_mode(struct drm_crtc *crtc)
{
	uint8_t out_mode;
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);

	if ((vcstate->output_mode == ROCKCHIP_OUT_MODE_AAAA &&
	     !(vp_data->feature & VOP_FEATURE_OUTPUT_10BIT)) ||
	    vcstate->output_if & VOP_OUTPUT_IF_BT656)
		out_mode = ROCKCHIP_OUT_MODE_P888;
	else
		out_mode = vcstate->output_mode;

	if (out_mode == ROCKCHIP_OUT_MODE_YUV420) {
		if (vop2->version == VOP_VERSION_RK3588 && output_if_is_dp(vcstate->output_if))
			out_mode = RK3588_DP_OUT_MODE_YUV420;
	} else if (out_mode == ROCKCHIP_OUT_MODE_YUV422) {
		if (vop2->version >= VOP_VERSION_RK3576 && output_if_is_edp(vcstate->output_if))
			out_mode = RK3576_EDP_OUT_MODE_YUV422;
		else if (vop2->version == VOP_VERSION_RK3588 &&
			 output_if_is_edp(vcstate->output_if))
			out_mode = RK3588_EDP_OUTPUT_MODE_YUV422;
		else if ((vop2->version == VOP_VERSION_RK3576 ||
			  vop2->version == VOP_VERSION_RK3572 ||
			  vop2->version == VOP_VERSION_RK3538) &&
			 output_if_is_hdmi(vcstate->output_if))
			out_mode = RK3576_HDMI_OUT_MODE_YUV422;
		else if (output_if_is_dp(vcstate->output_if))
			out_mode = RK3588_DP_OUT_MODE_YUV422;
	}

	VOP_MODULE_SET(vop2, vp, out_mode, out_mode);
}

/* VOP_OUTPUT_IF_* */
static const char *const vop2_output_if_name_list[] = {
	"RGB",
	"BT1120",
	"BT656",
	"LVDS0",
	"LVDS1",
	"MIPI0",
	"MIPI1",
	"eDP0",
	"eDP1",
	"DP0",
	"DP1",
	"HDMI0",
	"HDMI1",
	"DP2",
};

static char *vop2_bitmask_to_string(unsigned long mask, const char *const *name_list, int size)
{
	size_t len = 0;
	bool first = true;
	char *buf, *p;
	int bit;

	/* concat string with " | " */
	for_each_set_bit(bit, &mask, size) {
		if (!first)
			len += 3; /* strlen(" | ") */
		len += strlen(name_list[bit]);
		first = false;
	}

	buf = kzalloc(len + 1, GFP_KERNEL);
	if (!buf)
		return NULL;

	p = buf;
	first = true;
	for_each_set_bit(bit, &mask, size) {
		if (!first) {
			*p++ = ' ';
			*p++ = '|';
			*p++ = ' ';
		}

		len = strlen(name_list[bit]);
		memcpy(p, name_list[bit], len);
		p += len;

		first = false;
	}

	*p = '\0';

	return buf;
}

static inline char *vop2_output_if_to_string(unsigned long inf)
{
	return vop2_bitmask_to_string(inf, vop2_output_if_name_list,
				      ARRAY_SIZE(vop2_output_if_name_list));
}

/* vop2_layer_phy_id */
static const char *const vop2_layer_name_list[] = {
	"Cluster0",
	"Cluster1",
	"Esmart0",
	"Esmart1",
	"Smart0",
	"Smart1",
	"Cluster2",
	"Cluster3",
	"Esmart2",
	"Esmart3",
};

static char *vop2_plane_mask_to_string(unsigned long mask)
{
	return vop2_bitmask_to_string(mask, vop2_layer_name_list,
				      ARRAY_SIZE(vop2_layer_name_list));
}

static inline const char *vop2_plane_phys_id_to_string(unsigned long phys_id)
{
	if (phys_id == ROCKCHIP_VOP2_PHY_ID_INVALID)
		return "INVALID";

	if (WARN_ON(phys_id >= ARRAY_SIZE(vop2_layer_name_list)))
		return NULL;

	return vop2_layer_name_list[phys_id];
}

static bool vop2_is_left_right_or_odd_even_mode(struct rockchip_crtc_state *vcstate)
{
	if (!(vcstate->output_flags & ROCKCHIP_OUTPUT_DUAL_CHANNEL_LEFT_RIGHT_MODE) &&
	    !(vcstate->output_flags & ROCKCHIP_OUTPUT_DUAL_CHANNEL_ODD_EVEN_MODE))
		return false;

	return true;
}

static void vop2_toggle_dclk(struct vop2_video_port *vp)
{
	clk_prepare_enable(vp->dclk);
	if (!clk_get_rate(vp->dclk))
		clk_set_rate(vp->dclk, 148500000);
	udelay(20);
	clk_disable_unprepare(vp->dclk);
}

static int vop2_output_if_config(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct drm_display_mode *adjusted_mode = &crtc->state->adjusted_mode;
	struct vop2_clk *if_pixclk = NULL;
	struct vop2_clk *if_dclk = NULL;
	bool dclk_inv, yc_swap = false;
	int ret, port_mux;
	u32 val;

	dclk_inv = (vcstate->bus_flags & DRM_BUS_FLAG_PIXDATA_DRIVE_NEGEDGE) ? 1 : 0;
	val = (adjusted_mode->flags & DRM_MODE_FLAG_NHSYNC) ? 0 : BIT(HSYNC_POSITIVE);
	val |= (adjusted_mode->flags & DRM_MODE_FLAG_NVSYNC) ? 0 : BIT(VSYNC_POSITIVE);

	if (vcstate->output_if & VOP_OUTPUT_IF_RGB) {
		ret = vop2_calc_cru_cfg(crtc, VOP_OUTPUT_IF_RGB, &if_pixclk, &if_dclk);
		if (ret < 0)
			return ret;

		VOP_CTRL_SET(vop2, rgb_regdone_imd_en, 1);
		VOP_CTRL_SET(vop2, rgb_dclk_out_en, 1);
		VOP_CTRL_SET(vop2, rgb_en, 1);
		VOP_CTRL_SET(vop2, rgb_mux, vp_data->id);
		VOP_CTRL_SET(vop2, rgb_pin_pol, val);
		VOP_GRF_SET(vop2, sys_grf, grf_dclk_inv, dclk_inv);
		VOP_GRF_SET(vop2, ioc_grf, grf_dclk_inv, dclk_inv);
	}

	if (vcstate->output_if & VOP_OUTPUT_IF_BT1120) {
		ret = vop2_calc_cru_cfg(crtc, VOP_OUTPUT_IF_RGB, &if_pixclk, &if_dclk);
		if (ret < 0)
			return ret;

		VOP_CTRL_SET(vop2, rgb_regdone_imd_en, 1);
		VOP_CTRL_SET(vop2, rgb_dclk_out_en, 1);
		if (vop2->version == VOP_VERSION_RK3588) {
			VOP_CTRL_SET(vop2, bt1120_en, 3);
		} else {
			VOP_CTRL_SET(vop2, rgb_en, 1);
			VOP_CTRL_SET(vop2, bt1120_en, 1);
		}
		VOP_CTRL_SET(vop2, rgb_mux, vp_data->id);
		VOP_GRF_SET(vop2, sys_grf, grf_bt1120_clk_inv, !dclk_inv);
		VOP_GRF_SET(vop2, ioc_grf, grf_bt1120_clk_inv, !dclk_inv);
		VOP_CTRL_SET(vop2, bt1120_dclk_pol, !dclk_inv);
		yc_swap = vop2_output_yc_swap(vcstate->bus_format);
		VOP_CTRL_SET(vop2, bt1120_yc_swap, yc_swap);
	}

	if (vcstate->output_if & VOP_OUTPUT_IF_BT656) {
		ret = vop2_calc_cru_cfg(crtc, VOP_OUTPUT_IF_RGB, &if_pixclk, &if_dclk);
		if (ret < 0)
			return ret;

		VOP_CTRL_SET(vop2, rgb_regdone_imd_en, 1);
		VOP_CTRL_SET(vop2, rgb_dclk_out_en, 1);
		if (vop2->version == VOP_VERSION_RK3588) {
			VOP_CTRL_SET(vop2, bt656_en, 1);
		} else {
			VOP_CTRL_SET(vop2, rgb_en, 1);
			VOP_CTRL_SET(vop2, bt656_en, 1);
		}
		VOP_CTRL_SET(vop2, rgb_mux, vp_data->id);
		VOP_GRF_SET(vop2, sys_grf, grf_bt656_clk_inv, !dclk_inv);
		VOP_GRF_SET(vop2, ioc_grf, grf_bt656_clk_inv, !dclk_inv);
		VOP_CTRL_SET(vop2, bt656_dclk_pol, !dclk_inv);
		yc_swap = vop2_output_yc_swap(vcstate->bus_format);
		VOP_CTRL_SET(vop2, bt656_yc_swap, yc_swap);
	}

	if (vcstate->output_if & VOP_OUTPUT_IF_LVDS0) {
		VOP_CTRL_SET(vop2, lvds0_en, 1);
		VOP_CTRL_SET(vop2, lvds0_mux, vp_data->id);
		VOP_CTRL_SET(vop2, lvds_pin_pol, val);
		VOP_CTRL_SET(vop2, lvds_dclk_pol, dclk_inv);
	}

	if (vcstate->output_if & VOP_OUTPUT_IF_LVDS1) {
		VOP_CTRL_SET(vop2, lvds1_en, 1);
		VOP_CTRL_SET(vop2, lvds1_mux, vp_data->id);
		VOP_CTRL_SET(vop2, lvds_pin_pol, val);
		VOP_CTRL_SET(vop2, lvds_dclk_pol, dclk_inv);
	}

	if (vcstate->output_if & VOP_OUTPUT_IF_MIPI0) {
		ret = vop2_calc_cru_cfg(crtc, VOP_OUTPUT_IF_MIPI0, &if_pixclk, &if_dclk);
		if (ret < 0)
			return ret;
		VOP_CTRL_SET(vop2, mipi0_regdone_imd_en, 1);
		VOP_CTRL_SET(vop2, mipi0_dclk_out_en, 1);
		if (if_pixclk)
			VOP_CTRL_SET(vop2, mipi0_pixclk_div, if_pixclk->div_val);

		if (vcstate->output_flags & ROCKCHIP_OUTPUT_MIPI_DS_MODE)
			VOP_CTRL_SET(vop2, mipi0_ds_mode, 1);

		port_mux = vop2_get_mipi_port_mux(vop2, vp_data->id);
		VOP_CTRL_SET(vop2, mipi0_en, 1);
		VOP_CTRL_SET(vop2, mipi0_mux, port_mux);
		/*
		 * RK3576 DSI CTRL hsync/vsync polarity is positive and can't update,
		 * so set VOP hsync/vsync polarity as positive by default.
		 */
		if (vop2->version == VOP_VERSION_RK3576)
			val = BIT(HSYNC_POSITIVE) | BIT(VSYNC_POSITIVE);
		VOP_CTRL_SET(vop2, mipi_pin_pol, val);
		VOP_CTRL_SET(vop2, mipi_dclk_pol, dclk_inv);
		if (vcstate->hold_mode) {
			VOP_MODULE_SET(vop2, vp, edpi_te_en, !vcstate->soft_te);
			VOP_MODULE_SET(vop2, vp, edpi_wms_hold_en, 1);
		}
	}

	if (vcstate->output_if & VOP_OUTPUT_IF_MIPI1) {
		ret = vop2_calc_cru_cfg(crtc, VOP_OUTPUT_IF_MIPI1, &if_pixclk, &if_dclk);
		if (ret < 0)
			return ret;
		if (if_pixclk)
			VOP_CTRL_SET(vop2, mipi1_pixclk_div, if_pixclk->div_val);

		if (vcstate->output_flags & ROCKCHIP_OUTPUT_MIPI_DS_MODE)
			VOP_CTRL_SET(vop2, mipi1_ds_mode, 1);

		port_mux = vop2_get_mipi_port_mux(vop2, vp_data->id);

		VOP_CTRL_SET(vop2, mipi1_en, 1);
		VOP_CTRL_SET(vop2, mipi1_mux, port_mux);
		VOP_CTRL_SET(vop2, mipi_pin_pol, val);
		VOP_CTRL_SET(vop2, mipi_dclk_pol, dclk_inv);
		if (vcstate->hold_mode) {
			VOP_MODULE_SET(vop2, vp, edpi_te_en, !vcstate->soft_te);
			VOP_MODULE_SET(vop2, vp, edpi_wms_hold_en, 1);
		}
	}

	if (vop2_is_left_right_or_odd_even_mode(vcstate))
		vop2_setup_dual_channel_if(crtc);

	if (vcstate->output_if & VOP_OUTPUT_IF_eDP0) {
		ret = vop2_calc_cru_cfg(crtc, VOP_OUTPUT_IF_eDP0, &if_pixclk, &if_dclk);
		if (ret < 0)
			return ret;
		VOP_CTRL_SET(vop2, edp0_regdone_imd_en, 1);
		VOP_CTRL_SET(vop2, edp0_dclk_out_en, 1);
		if (if_pixclk && if_dclk) {
			VOP_CTRL_SET(vop2, edp0_pixclk_div, if_pixclk->div_val);
			VOP_CTRL_SET(vop2, edp0_dclk_div, if_dclk->div_val);
		}

		VOP_CTRL_SET(vop2, edp0_en, 1);
		VOP_CTRL_SET(vop2, edp0_mux, vp_data->id);
		VOP_CTRL_SET(vop2, edp_pin_pol, val);
		VOP_CTRL_SET(vop2, edp_dclk_pol, dclk_inv);
		VOP_GRF_SET(vop2, grf, grf_edp0_en, 1);
	}

	if (vcstate->output_if & VOP_OUTPUT_IF_eDP1) {
		ret = vop2_calc_cru_cfg(crtc, VOP_OUTPUT_IF_eDP1, &if_pixclk, &if_dclk);
		if (ret < 0)
			return ret;
		if (if_pixclk && if_dclk) {
			VOP_CTRL_SET(vop2, edp1_pixclk_div, if_pixclk->div_val);
			VOP_CTRL_SET(vop2, edp1_dclk_div, if_dclk->div_val);
		}

		VOP_CTRL_SET(vop2, edp1_en, 1);
		VOP_CTRL_SET(vop2, edp1_mux, vp_data->id);
		VOP_CTRL_SET(vop2, edp_pin_pol, val);
		VOP_CTRL_SET(vop2, edp_dclk_pol, dclk_inv);
		VOP_GRF_SET(vop2, grf, grf_edp1_en, 1);
	}

	if (vcstate->output_if & VOP_OUTPUT_IF_DP0) {
		ret = vop2_calc_cru_cfg(crtc, VOP_OUTPUT_IF_DP0, &if_pixclk, &if_dclk);
		if (ret < 0)
			return ret;

		VOP_CTRL_SET(vop2, dp0_dclk_out_en, 1);
		VOP_CTRL_SET(vop2, dp0_mux, vp_data->id);
		VOP_CTRL_SET(vop2, dp0_dclk_pol, 0);
		VOP_CTRL_SET(vop2, dp0_pin_pol, val);
	}

	if (vcstate->output_if & VOP_OUTPUT_IF_DP1) {
		ret = vop2_calc_cru_cfg(crtc, VOP_OUTPUT_IF_DP1, &if_pixclk, &if_dclk);
		if (ret < 0)
			return ret;

		VOP_CTRL_SET(vop2, dp1_dclk_out_en, 1);
		VOP_CTRL_SET(vop2, dp1_mux, vp_data->id);
		VOP_CTRL_SET(vop2, dp1_dclk_pol, 0);
		VOP_CTRL_SET(vop2, dp1_pin_pol, val);
	}

	if (vcstate->output_if & VOP_OUTPUT_IF_DP2) {
		ret = vop2_calc_cru_cfg(crtc, VOP_OUTPUT_IF_DP2, &if_pixclk, &if_dclk);
		if (ret < 0)
			return ret;

		VOP_CTRL_SET(vop2, dp2_dclk_out_en, 1);
		VOP_CTRL_SET(vop2, dp2_mux, vp_data->id);
		VOP_CTRL_SET(vop2, dp2_dclk_pol, 0);
		VOP_CTRL_SET(vop2, dp2_pin_pol, val);
	}

	if (vcstate->output_if & VOP_OUTPUT_IF_HDMI0) {
		ret = vop2_calc_cru_cfg(crtc, VOP_OUTPUT_IF_HDMI0, &if_pixclk, &if_dclk);
		if (ret < 0)
			return ret;
		VOP_CTRL_SET(vop2, hdmi0_regdone_imd_en, 1);
		VOP_CTRL_SET(vop2, hdmi0_dclk_out_en, 1);
		if (if_pixclk && if_dclk) {
			VOP_CTRL_SET(vop2, hdmi0_pixclk_div, if_pixclk->div_val);
			VOP_CTRL_SET(vop2, hdmi0_dclk_div, if_dclk->div_val);
		}

		if (vcstate->dsc_enable)
			VOP_GRF_SET(vop2, grf, grf_hdmi0_dsc_en, 1);

		val = vop2_get_hdmi_pol(vop2, adjusted_mode->flags);
		VOP_GRF_SET(vop2, grf, grf_hdmi0_en, 1);
		VOP_GRF_SET(vop2, vo1_grf, grf_hdmi0_pin_pol, val);

		VOP_CTRL_SET(vop2, hdmi0_en, 1);
		VOP_CTRL_SET(vop2, hdmi0_mux, vp_data->id);
		VOP_CTRL_SET(vop2, hdmi_pin_pol, val);
		VOP_CTRL_SET(vop2, hdmi_dclk_pol, 1);
	}

	if (vcstate->output_if & VOP_OUTPUT_IF_HDMI1) {
		ret = vop2_calc_cru_cfg(crtc, VOP_OUTPUT_IF_HDMI1, &if_pixclk, &if_dclk);
		if (ret < 0)
			return ret;

		if (if_pixclk && if_dclk) {
			VOP_CTRL_SET(vop2, hdmi1_pixclk_div, if_pixclk->div_val);
			VOP_CTRL_SET(vop2, hdmi1_dclk_div, if_dclk->div_val);
		}

		if (vcstate->dsc_enable)
			VOP_GRF_SET(vop2, grf, grf_hdmi1_dsc_en, 1);

		val = vop2_get_hdmi_pol(vop2, adjusted_mode->flags);
		VOP_GRF_SET(vop2, grf, grf_hdmi1_en, 1);
		VOP_GRF_SET(vop2, vo1_grf, grf_hdmi1_pin_pol, val);

		VOP_CTRL_SET(vop2, hdmi1_en, 1);
		VOP_CTRL_SET(vop2, hdmi1_mux, vp_data->id);
		VOP_CTRL_SET(vop2, hdmi_pin_pol, val);
		VOP_CTRL_SET(vop2, hdmi_dclk_pol, 1);
	}

	return 0;
}

static void vop2_post_timing_config(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	const struct vop_intr *intr = vp_data->intr;
	struct drm_display_mode *adjusted_mode = &crtc->state->adjusted_mode;
	u16 hsync_len = adjusted_mode->crtc_hsync_end - adjusted_mode->crtc_hsync_start;
	u16 hdisplay = adjusted_mode->crtc_hdisplay;
	u16 htotal = adjusted_mode->crtc_htotal;
	u16 hact_st = adjusted_mode->crtc_htotal - adjusted_mode->crtc_hsync_start;
	u16 hact_end = hact_st + hdisplay;
	u16 vdisplay = adjusted_mode->crtc_vdisplay;
	u16 vtotal = adjusted_mode->crtc_vtotal;
	u16 vsync_len = adjusted_mode->crtc_vsync_end - adjusted_mode->crtc_vsync_start;
	u16 vact_st = adjusted_mode->crtc_vtotal - adjusted_mode->crtc_vsync_start;
	u16 vact_end = vact_st + vdisplay;
	u32 val, act_end;

	VOP_MODULE_SET(vop2, vp, htotal_pw, (htotal << 16) | hsync_len);
	val = hact_st << 16;
	val |= hact_end;
	VOP_MODULE_SET(vop2, vp, hact_st_end, val);

	val = vact_st << 16;
	val |= vact_end;
	VOP_MODULE_SET(vop2, vp, vact_st_end, val);

	if (adjusted_mode->flags & DRM_MODE_FLAG_INTERLACE) {
		u16 vact_st_f1 = vtotal + vact_st + 1;
		u16 vact_end_f1 = vact_st_f1 + vdisplay;

		val = vact_st_f1 << 16 | vact_end_f1;
		VOP_MODULE_SET(vop2, vp, vact_st_end_f1, val);

		val = vtotal << 16 | (vtotal + vsync_len);
		VOP_MODULE_SET(vop2, vp, vs_st_end_f1, val);
		VOP_MODULE_SET(vop2, vp, dsp_interlace, 1);
		VOP_MODULE_SET(vop2, vp, dsp_field_pol, 1);
		VOP_MODULE_SET(vop2, vp, p2i_en, 1);
		vtotal += vtotal + 1;
		act_end = vact_end_f1;
	} else {
		VOP_MODULE_SET(vop2, vp, dsp_interlace, 0);
		VOP_MODULE_SET(vop2, vp, dsp_field_pol, 0);
		VOP_MODULE_SET(vop2, vp, p2i_en, 0);
		act_end = vact_end;
	}

	if (vp->xmirror_en)
		VOP_MODULE_SET(vop2, vp, dsp_x_mir_en, 1);

	VOP_INTR_SET(vop2, intr, line_flag_num[0], act_end);
	VOP_INTR_SET(vop2, intr, line_flag_num[1], act_end);

	VOP_MODULE_SET(vop2, vp, dsp_vtotal, vtotal);
	VOP_MODULE_SET(vop2, vp, dsp_vs_end, vsync_len);
}

static void vop2_crtc_atomic_enable(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct drm_crtc_state *old_cstate = drm_atomic_get_old_crtc_state(state, crtc);
	struct vop2_video_port *splice_vp;
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct drm_display_mode *adjusted_mode = &crtc->state->adjusted_mode;
	struct rockchip_dsc_sink_cap *dsc_sink_cap = &vcstate->dsc_sink_cap;
	u16 hdisplay = adjusted_mode->crtc_hdisplay;
	u16 vdisplay = adjusted_mode->crtc_vdisplay;
	bool interlaced = !!(adjusted_mode->flags & DRM_MODE_FLAG_INTERLACE);
	char clk_name[32];
	struct vop2_clk *dclk, *dclk_out, *dclk_core;
	unsigned long dclk_rate;
	int splice_en = 0;
	int ret;
	char *output_if_string;

	if (old_cstate && old_cstate->self_refresh_active) {
		vop2_crtc_atomic_exit_psr(crtc, old_cstate);

		return;
	}

	vop2->active_vp_mask |= BIT(vp->id);
	vop2->active_display_mask |= BIT(vp->id);
	vop2_set_system_status(vop2, true);
	rockchip_request_late_resume();

	output_if_string = vop2_output_if_to_string(vcstate->output_if);
	vop2_lock(vop2);
	DRM_DEV_INFO(vop2->dev,
		     "Update mode to %dx%d%s%d, type: %d(if:%s, flag:0x%x) for vp%d dclk: %llu\n",
		     hdisplay, adjusted_mode->vdisplay, interlaced ? "i" : "p",
		     drm_mode_vrefresh(adjusted_mode),
		     vcstate->output_type, output_if_string,
		     vcstate->output_flags, vp->id,
		     (unsigned long long)adjusted_mode->crtc_clock * 1000);
	kfree(output_if_string);

	if (adjusted_mode->hdisplay > VOP2_MAX_VP_OUTPUT_WIDTH) {
		vcstate->splice_mode = true;
		splice_vp = &vop2->vps[vp_data->splice_vp_id];
		splice_vp->splice_mode_right = true;
		splice_vp->left_vp = vp;
		splice_en = 1;
		vop2->active_vp_mask |= BIT(splice_vp->id);
	}

	if (vcstate->output_flags & ROCKCHIP_OUTPUT_DUAL_CONNECTOR_SPLIT_MODE)
		vcstate->output_flags |= ROCKCHIP_OUTPUT_DUAL_CHANNEL_LEFT_RIGHT_MODE;

	if (vcstate->dsc_enable) {
		int k = 1;

		if (vcstate->output_flags & ROCKCHIP_OUTPUT_DUAL_CHANNEL_LEFT_RIGHT_MODE)
			k = 2;

		vcstate->dsc_id = vcstate->output_if & (VOP_OUTPUT_IF_MIPI0 | VOP_OUTPUT_IF_HDMI0) ? 0 : 1;
		vcstate->dsc_slice_num = hdisplay / dsc_sink_cap->slice_width / k;
		vcstate->dsc_pixel_num = vcstate->dsc_slice_num > 4 ? 4 : vcstate->dsc_slice_num;

		vop2_calc_dsc_clk(crtc);
		DRM_DEV_INFO(vop2->dev, "Enable DSC%d slice:%dx%d, slice num:%d\n",
			     vcstate->dsc_id, dsc_sink_cap->slice_width,
			     dsc_sink_cap->slice_height, vcstate->dsc_slice_num);
	}

	vop2_initial(crtc);
	/*
	 * The VOP registers are accessible now (vop2_initial() takes the
	 * runtime PM reference on the first enable): allow the CRC block
	 * programming below and any debugfs-triggered reconfiguration.
	 */
	if (vop2->data->crc_region_nr)
		vop2_crc_set_vop_enabled(vp, true);
	vcstate->vdisplay = vdisplay;
	vcstate->mode_update = vop2_crtc_mode_update(crtc);
	if (vcstate->mode_update)
		vop2_disable_all_planes_for_crtc(crtc);

	vp->output_if = vcstate->output_if;
	vp->dclk_div = 1;

	ret = vop2_output_if_config(crtc);
	if (ret < 0)
		goto out;

	VOP_MODULE_SET(vop2, vp, splice_en, splice_en);

	vop2_post_timing_config(crtc);

	/*
	 * when display interface support vrr, config vtotal
	 * valid immediately except HDMI QMS-VRR and TFRSYNC-VRR.
	 * HDMI QMS-VRR and TFRSYNC-VRR require cfg done to accurately
	 * handle the vrr process.
	 */
	if (vcstate->max_refresh_rate && vcstate->min_refresh_rate &&
	    vcstate->hdmi_vrr.vrr_type != HDMI_QMS_VRR &&
	    vcstate->hdmi_vrr.vrr_type != HDMI_TFRSYNC_VRR)
		VOP_MODULE_SET(vop2, vp, sw_dsp_vtotal_imd, 1);

	/*
	 * After HDMI HPD or when waking up from standby, if the
	 * Gaming VRR mode is not exited, VOP timing dynamic changes
	 * will occur immediately.
	 */
	if (vcstate->hdmi_vrr.vrr_type == HDMI_GAMING_VRR) {
		vcstate->hdmi_vrr.emp_frame_gap = VOP2_HDMI_EMP_FRAME_GAP;
		vcstate->hdmi_vrr.refresh_rate_ready_to_change = false;
	}

	snprintf(clk_name, sizeof(clk_name), "dclk_out%d", vp->id);
	dclk_out = vop2_clk_get(vop2, clk_name);
	snprintf(clk_name, sizeof(clk_name), "dclk_core%d", vp->id);
	dclk_core = vop2_clk_get(vop2, clk_name);
	if (dclk_out && dclk_core) {
		DRM_DEV_INFO(vop2->dev, "%s div: %d %s div: %d\n",
			     __clk_get_name(dclk_out->hw.clk), dclk_out->div_val,
			     __clk_get_name(dclk_core->hw.clk), dclk_core->div_val);
		VOP_MODULE_SET(vop2, vp, dclk_src_sel, 0);
		VOP_MODULE_SET(vop2, vp, dclk_out_div, dclk_out->div_val);
		VOP_MODULE_SET(vop2, vp, dclk_core_div, dclk_core->div_val);
	}

	snprintf(clk_name, sizeof(clk_name), "dclk%d", vp->id);
	dclk = vop2_clk_get(vop2, clk_name);

	/*
	 * use HDMI_PHY_PLL as dclk source under 4K@60 if it is available,
	 * otherwise use system cru as dclk source.
	 */
	ret = vop2_clk_set_parent_extend(vp, vcstate, true);
	if (ret < 0)
		goto out;

	/*
	 * For RK3576 MIPI/DSI output, switch dclk_src parent from vpll
	 * to cpll. This prevents DP's vpll reprogramming from breaking
	 * DSI pixel clock when both displays are active.
	 * cpll at 1000MHz supports 720x1280@60 exactly (1000/12=83.33MHz).
	 */
	if (vop2->version == VOP_VERSION_RK3576 &&
	    (vcstate->output_if & (VOP_OUTPUT_IF_MIPI0 | VOP_OUTPUT_IF_MIPI1))) {
		struct clk_hw *dclk_hw = __clk_get_hw(vp->dclk);
		if (dclk_hw) {
			struct clk_hw *src_hw = clk_hw_get_parent(dclk_hw);
			if (src_hw) {
				struct clk *cpll = __clk_lookup("cpll");
				if (cpll)
					clk_set_parent(src_hw->clk, cpll);
			}
		}
	}
	if (dclk)
		dclk_rate = dclk->rate;
	else
		dclk_rate = adjusted_mode->crtc_clock * 1000 / vp->dclk_div;
	rockchip_drm_dclk_set_rate(vop2->version, vp->dclk, dclk_rate);
	DRM_DEV_INFO(vop2->dev, "set %s to %ld, get %ld\n",
		     __clk_get_name(vp->dclk), dclk_rate, clk_get_rate(vp->dclk));

	if (vp_data->feature & VOP_FEATURE_OVERSCAN)
		/* yuv_overlay is stale here: replicate the atomic_begin() derivation */
		vop2_post_config(crtc, post_sharp_enabled(crtc) ||
				 is_yuv_output(vcstate->bus_format));

	VOP_MODULE_SET(vop2, vp, almost_full_or_en, 1);
	VOP_MODULE_SET(vop2, vp, line_flag_or_en, 1);

	if (vcstate->dsc_enable) {
		if (vcstate->output_flags & ROCKCHIP_OUTPUT_DUAL_CHANNEL_LEFT_RIGHT_MODE) {
			vop2_crtc_enable_dsc(crtc, old_cstate, 0);
			vop2_crtc_enable_dsc(crtc, old_cstate, 1);
		} else {
			vop2_crtc_enable_dsc(crtc, old_cstate, vcstate->dsc_id);
		}
	}
	/* For RK3588, the reset value of background is 0xa0080200,
	 * which will enable background and output a grey image. But
	 * the reset value is just valid in first frame and disable
	 * in follow frames. If the panel backlight is valid before
	 * follow frames. The screen may flick a grey image. To avoid
	 * this phenomenon appear, setting black background after
	 * reset vop
	 */
	if (vop2->version == VOP_VERSION_RK3588)
		VOP_MODULE_SET(vop2, vp, dsp_background, 0x80000000);

	/*
	 * When enable ACM[bypass = 0] will lead to timing error,
	 * so enable ACM by default.
	 */
	if ((vp_data->feature & VOP_FEATURE_POST_ACM) && !vp->mcu_timing.mcu_pix_total) {
		writel(0, vop2->acm_res.regs + RK3528_ACM_CTRL);
		VOP_MODULE_SET(vop2, vp, acm_bypass_en, 0);
	}
	if (is_vop3(vop2))
		vop3_setup_pipe_dly(vp, NULL);
	if (vp_data->feature & VOP_FEATURE_DOVI)
		vop2_dovi_init(crtc);

	vop2_crtc_setup_output_mode(crtc);

	vop2_cfg_done(crtc);

	/*
	 * when clear standby bits, it will take effect immediately,
	 * This means the vp will start scan out immediately with
	 * the timing it been configured before.
	 * So we must make sure release standby after the display
	 * timing is correctly configured.
	 * This is important when switch resolution, such as
	 * 4K-->720P:
	 * if we release standby before 720P timing is configured,
	 * the VP will start scan out immediately with 4K timing,
	 * when we switch dclk to 74.25MHZ, VP timing is still 4K,
	 * so VP scan out with 4K timing at 74.25MHZ dclk, this is
	 * very slow, than this will trigger vblank timeout.
	 *
	 */
	VOP_MODULE_SET(vop2, vp, standby, 0);

	if (vp->mcu_timing.mcu_pix_total) {
		vop3_set_out_mode(crtc, vcstate->output_mode);
		vop3_mcu_mode_setup(crtc);
	}

	drm_crtc_vblank_on(crtc);
	/*
	 * restore the lut table.
	 */
	if (vp->gamma_lut_active) {
		vop2_crtc_load_lut(crtc);
		vop2_cfg_done(crtc);
		vop2_wait_for_fs_by_done_bit_status(vp);
	}

	/*
	 * Re-arm the region CRC block if a source was active before the
	 * CRTC was disabled: the VOP may have lost power and the CRC
	 * registers with it.  Must run past the standby release above:
	 * vop2_crc_config() waits for its cfg_done to latch at a frame
	 * start, and in standby the VP is not scanning, so the done bit
	 * would never clear (100 ms timeout on every enable).  Same
	 * discipline as the gamma reload wait just above.
	 */
	if (vop2->data->crc_region_nr && vp->crc_active)
		vop2_crc_config(vp);

	if (vp->luma_avg_en)
		vop2_luma_avg_control(crtc, true);

	/*
	 * In RK3588 VOP, HDMI1/eDP1 MUX1 module's reset signal should be released
	 * when PD_VOP turn on. If this reset signal is not be released, the HDMI1
	 * or eDP1 output interface can't work normally.
	 * However, If the deassert signal want to transfer to HDMI/eDP MUX0/1 and
	 * take effect, it need the video port0 dclk's source clk work a few moment.
	 * In some cases, the video port0 dclk's source clk is disabled(now only the
	 * hdmi0/1 phy pll as the dclk source parent will appear) after PD_VOP turn
	 * on, for example, vidoe port0 dclk source select hdmi phy pll. To fix
	 * this issue, enable video port0 dclk for a few monent when active a video
	 * port which attach to eDP/HDMI.
	 * The hdmiedp0_pix_clk_div and hdmiedp0_dclk_div module attach reset signal to
	 * dclk_vp0_reset. The hdmiedp1_pix_clk_div and hdmiedp1_dclk_div module attach
	 * reset signal to dclk_vp1_reset. If the hdmiedp1_pix_clk_div and
	 * hdmiedp1_dclk_div module is used. The dclk_vp1 should enable a few moment to
	 * release the dclk_vp1_reset. If the hdmiedp0_pixel_clk_div and
	 * hdmiedp0_dclk_div module is used. The dclk_vp0 should do the same work.
	 */
	if (vop2->version == VOP_VERSION_RK3588) {
		if (vp->id != 0 && (vp->output_if & (VOP_OUTPUT_IF_eDP0 | VOP_OUTPUT_IF_HDMI0 |
						     VOP_OUTPUT_IF_eDP1 | VOP_OUTPUT_IF_HDMI1))) {
			struct vop2_video_port *vp0 = &vop2->vps[0];

			vop2_toggle_dclk(vp0);
		}

		if (vp->id != 1 && (vp->output_if & (VOP_OUTPUT_IF_eDP1 | VOP_OUTPUT_IF_HDMI1))) {
			struct vop2_video_port *vp1 = &vop2->vps[1];

			vop2_toggle_dclk(vp1);
		}
	}
out:
	vop2_unlock(vop2);
}

static int vop2_zpos_cmp(const void *a, const void *b)
{
	struct vop2_zpos *pa = (struct vop2_zpos *)a;
	struct vop2_zpos *pb = (struct vop2_zpos *)b;

	if (pa->zpos != pb->zpos)
		return pa->zpos - pb->zpos;
	else
		return pa->plane->base.id - pb->plane->base.id;
}

static bool vop2_blob_changed(struct drm_property_blob *new_blob,
			      struct drm_property_blob *old_blob)
{
	/* blob is not created after boot */
	if (!old_blob && !new_blob)
		return false;

	/* blob has been created */
	if (!old_blob && new_blob)
		return true;

	/* blob has been destroyed */
	if (old_blob && !new_blob)
		return true;

	/* blob data has been updated */
	if ((old_blob && new_blob) &&
	    ((new_blob->length != old_blob->length) ||
	     memcmp(new_blob->data, old_blob->data, new_blob->length)))
		return true;

	return false;
}

static bool vop2_update_acm_info(struct vop2_video_port *vp,
				 struct rockchip_crtc_state *new_vcstate,
				 struct rockchip_crtc_state *old_vcstate)
{
	struct drm_property_blob *old_blob = old_vcstate->acm_lut_data;
	struct drm_property_blob *new_blob = new_vcstate->acm_lut_data;
	bool ret;

	ret = vop2_blob_changed(new_blob, old_blob);

	if (!ret)
		return ret;

	if (new_blob)
		memcpy(&vp->acm_info, new_blob->data, sizeof(struct post_acm));
	else
		memset(&vp->acm_info, 0, sizeof(struct post_acm));

	return ret;
}

static void vop2_update_post_csc_info(struct vop2_video_port *vp,
				      struct rockchip_crtc_state *new_vcstate,
				      struct rockchip_crtc_state *old_vcstate)
{
	struct drm_property_blob *old_blob = old_vcstate->post_csc_data;
	struct drm_property_blob *new_blob = new_vcstate->post_csc_data;
	bool ret;

	ret = vop2_blob_changed(new_blob, old_blob);

	if (!ret)
		return;

	if (new_blob)
		memcpy(&vp->csc_info, new_blob->data, sizeof(struct post_csc));
	else
		memset(&vp->csc_info, 0, sizeof(struct post_csc));
}

/*
 * DOVI will set mode changed at the following case:
 * (1) Enter or Exit dovi output mode[judge by old/new crtc state];
 * (2) Keep dovi output mode, and change from non dovi video to dovi video[judge
 *     by core1 bypass_composer state], except dovi_mode changed to non zero value
 *     by userspace.
 */
static bool vop2_dovi_mode_changed(struct drm_crtc *crtc,
				   struct drm_atomic_state *state)
{
	struct drm_crtc_state *new_crtc_state = drm_atomic_get_new_crtc_state(state, crtc);
	struct drm_crtc_state *old_crtc_state = drm_atomic_get_old_crtc_state(state, crtc);
	struct rockchip_crtc_state *new_vcstate = to_rockchip_crtc_state(new_crtc_state);
	struct rockchip_crtc_state *old_vcstate = to_rockchip_crtc_state(old_crtc_state);
	struct drm_property_blob *new_blob = new_vcstate->hdr_ext_data;
	struct drm_property_blob *old_blob = old_vcstate->hdr_ext_data;
	struct rockchip_drm_private *private = crtc->dev->dev_private;
	struct hdr_extend *old_hdr_data, *new_hdr_data;
	bool mode_changed = false;

	if (!old_blob && new_blob) {
		new_hdr_data = (struct hdr_extend *)new_vcstate->hdr_ext_data->data;
		if (new_hdr_data->hdr_type == HDR_DOVI)
			mode_changed = true;
	} else if (!new_blob && old_blob) {
		old_hdr_data = (struct hdr_extend *)old_vcstate->hdr_ext_data->data;
		if (old_hdr_data->hdr_type == HDR_DOVI)
			mode_changed = true;
	} else if (old_blob && new_blob) {
		struct dovi_regs *old_dovi_reg_data, *new_dovi_reg_data;

		new_hdr_data = (struct hdr_extend *)new_vcstate->hdr_ext_data->data;
		old_hdr_data = (struct hdr_extend *)old_vcstate->hdr_ext_data->data;
		if (old_hdr_data->hdr_type != new_hdr_data->hdr_type) {
			mode_changed = true;
		} else if (old_hdr_data->hdr_type == new_hdr_data->hdr_type &&
			   old_hdr_data->hdr_type == HDR_DOVI &&
			   private->dovi_mode == 0) {
			old_dovi_reg_data = &old_hdr_data->dovi_data;
			new_dovi_reg_data = &new_hdr_data->dovi_data;

			/* dovi core1 bypass_composer change from 1 to 0 must enter mode_changed */
			if ((old_dovi_reg_data->core1[1] & BIT(0)) == 1 &&
			    (new_dovi_reg_data->core1[1] & BIT(0)) == 0) {
				mode_changed = true;
				DRM_INFO("dovi core1 bypass_composer from 1 to 0\n");
			}
		}
	}

	return mode_changed;
}

static int vop2_crtc_atomic_check(struct drm_crtc *crtc,
				  struct drm_atomic_state *state)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2_video_port *splice_vp;
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	struct drm_crtc_state *new_crtc_state = drm_atomic_get_new_crtc_state(state, crtc);
	struct drm_crtc_state *old_crtc_state = drm_atomic_get_old_crtc_state(state, crtc);
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	struct rockchip_crtc_state *new_vcstate = to_rockchip_crtc_state(new_crtc_state);
	struct rockchip_crtc_state *old_vcstate = to_rockchip_crtc_state(old_crtc_state);
	struct drm_display_mode *adjusted_mode = &new_crtc_state->adjusted_mode;
	unsigned long flags;

	if (vop2_has_feature(vop2, VOP_FEATURE_SPLICE)) {
		if (adjusted_mode->hdisplay > VOP2_MAX_VP_OUTPUT_WIDTH) {
			new_vcstate->splice_mode = true;
			splice_vp = &vop2->vps[vp_data->splice_vp_id];
			splice_vp->splice_mode_right = true;
			splice_vp->left_vp = vp;
		}
	}

	if (old_vcstate->request_refresh_rate != new_vcstate->request_refresh_rate)
		vp->refresh_rate_change = true;
	else if ((new_crtc_state->active_changed || new_crtc_state->mode_changed) &&
		 (new_vcstate->request_refresh_rate >= new_vcstate->min_refresh_rate &&
		  new_vcstate->request_refresh_rate <= new_vcstate->max_refresh_rate))
		vp->refresh_rate_change = true;
	else
		vp->refresh_rate_change = false;

	vop2_update_post_csc_info(vp, new_vcstate, old_vcstate);

	if (vop2_update_acm_info(vp, new_vcstate, old_vcstate) ||
	    new_crtc_state->active_changed)
		vp->acm_state_changed = true;
	else
		vp->acm_state_changed = false;

	if (vp_data->feature & VOP_FEATURE_DOVI)
		new_crtc_state->mode_changed |=
			vop2_dovi_mode_changed(crtc, state);

	spin_lock_irqsave(&vop2->irq_lock, flags);
	if (output_if_is_hdmi(new_vcstate->output_if)) {
		if (new_crtc_state->vrr_enabled != old_crtc_state->vrr_enabled) {
			new_vcstate->hdmi_vrr.emp_frame_gap = VOP2_HDMI_EMP_FRAME_GAP;
			new_vcstate->hdmi_vrr.refresh_rate_ready_to_change = false;
		}

		if (new_crtc_state->vrr_enabled)
			new_vcstate->hdmi_vrr.vrr_type = HDMI_GAMING_VRR;
		else if (new_vcstate->hdmi_vrr.next_tfr_val)
			new_vcstate->hdmi_vrr.vrr_type = HDMI_QMS_VRR;
		else if (new_vcstate->request_refresh_rate &&
			(new_vcstate->request_refresh_rate >= new_vcstate->min_refresh_rate &&
			new_vcstate->request_refresh_rate <= new_vcstate->max_refresh_rate))
			new_vcstate->hdmi_vrr.vrr_type = HDMI_TFRSYNC_VRR;
		else
			new_vcstate->hdmi_vrr.vrr_type = HDMI_VRR_OFF;
	} else {
		new_vcstate->hdmi_vrr.vrr_type = HDMI_VRR_OFF;
	}
	spin_unlock_irqrestore(&vop2->irq_lock, flags);

	return 0;
}

static void vop3_disable_dynamic_hdr(struct vop2_video_port *vp, uint8_t win_phys_id)
{
	struct vop2 *vop2 = vp->vop2;
	struct vop2_win *win = vop2_find_win_by_phys_id(vop2, win_phys_id);
	struct drm_plane *plane = &win->base;
	struct drm_plane_state *pstate = plane->state;
	struct vop2_plane_state *vpstate = to_vop2_plane_state(pstate);

	VOP_MODULE_SET(vop2, vp, hdr10_en, 0);
	VOP_MODULE_SET(vop2, vp, hdrvivid_en, 0);
	VOP_MODULE_SET(vop2, vp, hdrvivid_bypass_en, 0);
	VOP_MODULE_SET(vop2, vp, hdr_lut_update_en, 0);
	VOP_MODULE_SET(vop2, vp, sdr2hdr_en, 0);
	VOP_MODULE_SET(vop2, vp, sdr2hdr_path_en, 0);
	VOP_MODULE_SET(vop2, vp, sdr2hdr_auto_gating_en, 1);

	vp->hdr_en = false;
	vp->hdr_in = false;
	vp->hdr_out = false;
	vp->sdr2hdr_en = false;
	vpstate->hdr_in = false;
	vpstate->hdr2sdr_en = false;
}

static
void vop3_setup_dynamic_metadata_for_emp(struct vop2_video_port *vp, uint32_t *data, uint32_t len)
{
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	struct rockchip_gem_object *metadata_gem_obj;
	int i;
	u32 *metadata_kvaddr;
	dma_addr_t metadata_mst;
	u32 offset = vp->rockchip_crtc.frame_count % 2 ? 0 : len;

	if (!(vp_data->feature & VOP_FEATURE_DYNAMIC_METADATA_EMP)) {
		DRM_ERROR("vp is not support dynamic metadata\n");
		return;
	}

	if (!data) {
		DRM_ERROR("dynamic metadata is null\n");
		return;
	}

	if (!vp->hdr_dynamic_metadata_gem_obj) {
		metadata_gem_obj = rockchip_gem_create_object(vop2->drm_dev,
			len * 4 * 2, true, 0);
		if (IS_ERR(metadata_gem_obj)) {
			DRM_ERROR("create hdr lut obj failed\n");
			return;
		}
		vp->hdr_dynamic_metadata_gem_obj = metadata_gem_obj;
	}

	metadata_kvaddr = (u32 *)vp->hdr_dynamic_metadata_gem_obj->kvaddr + offset;
	metadata_mst = vp->hdr_dynamic_metadata_gem_obj->dma_addr;

	for (i = 0; i < len; i++)
		*metadata_kvaddr++ = data[i];

	VOP_CTRL_SET(vop2, metadata_rid, vp_data->metadata_rid);
	VOP_CTRL_SET(vop2, metadata_size, len * 4 - 1);
	VOP_CTRL_SET64(vop2, metadata_mst, metadata_mst);
	VOP_CTRL_SET(vop2, metadata_lut_en, 1);
	VOP_CTRL_SET(vop2, lut_dma_en, 1);
}

static void vop3_rk3528_s2h_config(struct vop2_video_port *vp, struct hdrvivid_regs *hdrvivid_data)
{
	struct vop2 *vop2 = vp->vop2;
	int i;

	vop2_writel(vop2, RK3528_SDR2HDR_CTRL, hdrvivid_data->sdr2hdr_ctrl);
	vop2_writel(vop2, RK3528_HDRVIVID_CTRL, hdrvivid_data->hdrvivid_ctrl);

	VOP_MODULE_SET(vop2, vp, sdr2hdr_en, vp->sdr2hdr_en);
	VOP_MODULE_SET(vop2, vp, sdr2hdr_path_en, vp->sdr2hdr_en);
	VOP_MODULE_SET(vop2, vp, sdr2hdr_auto_gating_en, vp->sdr2hdr_en ? 0 : 1);

	vop2_writel(vop2, RK3528_SDR_CFG_COE0, hdrvivid_data->sdr2hdr_coe0);
	vop2_writel(vop2, RK3528_SDR_CFG_COE1, hdrvivid_data->sdr2hdr_coe1);
	vop2_writel(vop2, RK3528_SDR_CSC_COE00_01, hdrvivid_data->sdr2hdr_csc_coe00_01);
	vop2_writel(vop2, RK3528_SDR_CSC_COE02_10, hdrvivid_data->sdr2hdr_csc_coe02_10);
	vop2_writel(vop2, RK3528_SDR_CSC_COE11_12, hdrvivid_data->sdr2hdr_csc_coe11_12);
	vop2_writel(vop2, RK3528_SDR_CSC_COE20_21, hdrvivid_data->sdr2hdr_csc_coe20_21);
	vop2_writel(vop2, RK3528_SDR_CSC_COE22, hdrvivid_data->sdr2hdr_csc_coe22);

	for (i = 0; i < RK_SDR2HDR_INVGAMMA_CURVE_LENGTH; i++)
		vop2_writel(vop2, RK3528_SDRINVGAMMA_CURVE + i * 4,
			hdrvivid_data->sdrinvgamma_curve[i]);

	for (i = 0; i < RK_SDR2HDR_INVGAMMA_S_IDX_LENGTH; i++)
		vop2_writel(vop2, RK3528_SDRINVGAMMA_STARTIDX + i * 4,
			hdrvivid_data->sdrinvgamma_startidx[i]);

	for (i = 0; i < RK_SDR2HDR_INVGAMMA_C_IDX_LENGTH; i++)
		vop2_writel(vop2, RK3528_SDRINVGAMMA_CHANGEIDX + i * 4,
			hdrvivid_data->sdrinvgamma_changeidx[i]);

	for (i = 0; i < RK_SDR2HDR_SMGAIN_LENGTH; i++)
		vop2_writel(vop2, RK3528_SDR_SMGAIN + i * 4, hdrvivid_data->sdr_smgain[i]);
}

static void vop3_setup_hdr_data(struct vop2_video_port *vp, uint8_t win_phys_id, u8 layer)
{
	struct vop2 *vop2 = vp->vop2;
	struct vop2_win *win = vop2_find_win_by_phys_id(vop2, win_phys_id);
	struct drm_plane *plane = &win->base;
	struct drm_plane_state *pstate = plane->state;
	struct vop2_plane_state *vpstate = to_vop2_plane_state(pstate);
	struct drm_crtc_state *cstate = vp->rockchip_crtc.crtc.state;
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(cstate);
	unsigned long win_mask = vp->win_mask;
	/* hdr data used by platforms prior to rk3572 */
	struct hdrvivid_regs *hdrvivid_data = NULL;
	struct hdr_extend *hdr_extend = NULL;
	/* hdr data used by rk3572 and subsequent platforms. */
	struct rk_plane_extend_data *extend_data = NULL;
	struct hdr_data *hdr_data = NULL;
	/* emp metadata */
	uint32_t *hdrvivid_dynamic_metadata = NULL;
	struct rockchip_gem_object *lut_gem_obj;
	bool has_sdr_layer = false;
	uint32_t hdr_mode;
	int i;
	u32 *tone_lut_kvaddr;
	dma_addr_t tone_lut_mst;
	uint32_t length;
	enum vop_hdr_format hdr_format;
	uint8_t adapt_mode = 0;

	if (vop2->version < VOP_VERSION_RK3572) {
		vp->hdr_en = false;
		vp->hdr_in = false;
		vp->hdr_out = false;
		vp->sdr2hdr_en = false;
		vpstate->hdr_in = false;
		vpstate->hdr2sdr_en = false;

		if (!vcstate->hdr_ext_data)
			return;

		hdr_extend = (struct hdr_extend *)vcstate->hdr_ext_data->data;
		hdrvivid_data = &hdr_extend->hdrvivid_data;

		if (!hdrvivid_data)
			return;

		hdr_mode = hdrvivid_data->hdr_mode;
		length = RK_HDRVIVID_TONE_SCA_AXI_TAB_LENGTH;
		hdr_format = hdr_extend->hdr_type & RK_HDR_TYPE_MASK;
		hdrvivid_dynamic_metadata = hdrvivid_data->hdrvivid_dynamic_metadata;

		if (hdr_mode > SDR2HLG && hdr_mode != SDR2HDR10_USERSPACE &&
		    hdr_mode != SDR2HLG_USERSPACE) {
			DRM_ERROR("Invalid HDR mode:%d, beyond the mode range\n", hdr_mode);
			return;
		}

		/* adjust userspace hdr mode value to kernel value */
		if (hdr_mode == SDR2HDR10_USERSPACE)
			hdr_mode = SDR2HDR10;
		if (hdr_mode == SDR2HLG_USERSPACE)
			hdr_mode = SDR2HLG;
	} else {
		/*
		 * For rk3572 and later platforms, the s2h functionality is independently
		 * implemented by the cgc-s2h module. Unlike platforms prior to the RK3572,
		 * where s2h was handled by the hdr module.
		 */
		if (!vpstate->ext_data)
			return;

		extend_data = (struct rk_plane_extend_data *)vpstate->ext_data->data;
		hdr_data = &extend_data->hdr_data;

		if (!hdr_data)
			return;

		adapt_mode = (hdr_data->hdr_input_type & RK_HDR_ADAPT_MODE_MASK) >> 16;
		hdr_mode = hdr_data->hdr_mode;
		length = RK_HDR_CGC_AXI_TAB_LENGTH;
		hdr_format = hdr_data->hdr_input_type & RK_HDR_TYPE_MASK;
		hdrvivid_dynamic_metadata = hdr_data->hdrvivid_dynamic_metadata;

		if (hdr_mode > HDR102SDR) {
			DRM_ERROR("Invalid HDR mode:%d, beyond the mode range\n", hdr_mode);
			return;
		}
	}

	if (hdr_mode <= HDR102SDR && vpstate->eotf != HDMI_EOTF_SMPTE_ST2084 &&
	    vpstate->eotf != HDMI_EOTF_BT_2100_HLG) {
		DRM_ERROR("Invalid HDR mode:%d, mismatch plane eotf:%d\n", hdr_mode,
			  vpstate->eotf);
		return;
	}

	vp->hdrvivid_mode = hdr_mode;
	vcstate->yuv_overlay = false;

	if (hdr_mode <= HDR102SDR) {
		vp->hdr_en = true;
		vp->hdr_in = true;
		vpstate->hdr_in = true;
	} else {
		vp->sdr2hdr_en = true;
	}

	has_sdr_layer = vop2_vp_has_sdr_layer(vop2, win_mask);

	if (hdr_mode == PQHDR2SDR_WITH_DYNAMIC || hdr_mode == HLG2SDR_WITH_DYNAMIC ||
	    hdr_mode == HLG2SDR_WITHOUT_DYNAMIC || hdr_mode == HDR102SDR) {
		vpstate->hdr2sdr_en = true;
	} else {
		vp->hdr_out = true;
		if (has_sdr_layer)
			vp->sdr2hdr_en = true;
	}

	if (!vp->hdr_lut_gem_obj) {
		lut_gem_obj = rockchip_gem_create_object(vop2->drm_dev, length * 4, true, 0);
		if (IS_ERR(lut_gem_obj)) {
			DRM_ERROR("create hdr lut obj failed\n");
			return;
		}
		vp->hdr_lut_gem_obj = lut_gem_obj;
	}

	tone_lut_kvaddr = (u32 *)vp->hdr_lut_gem_obj->kvaddr;
	tone_lut_mst = vp->hdr_lut_gem_obj->dma_addr;

	/**
	 * Config hdr ctrl registers
	 */
	VOP_MODULE_SET(vop2, vp, hdr10_en, vp->hdr_en);
	if (vp->hdr_en) {
		VOP_MODULE_SET(vop2, vp, hdrvivid_en, (hdr_mode == HDR_BYPASS) ? 0 : 1);
		VOP_MODULE_SET(vop2, vp, hdrvivid_path_mode,
			       (hdr_mode == HDR102SDR) ? PQHDR2SDR_WITH_DYNAMIC : hdr_mode);
		VOP_MODULE_SET(vop2, vp, hdrvivid_bypass_en, (hdr_mode == HDR_BYPASS) ? 1 : 0);
	} else {
		VOP_MODULE_SET(vop2, vp, hdrvivid_en, 0);
	}

	/* For rk3528/rk3576 */
	if (hdrvivid_data) {
		/* For rk3528/rk3576 sdr2hdr */
		vop3_rk3528_s2h_config(vp, hdrvivid_data);

		vop2_writel(vop2, RK3528_HDR_PQ_GAMMA, hdrvivid_data->hdr_pq_gamma);
		vop2_writel(vop2, RK3528_HLG_RFIX_SCALEFAC, hdrvivid_data->hlg_rfix_scalefac);
		vop2_writel(vop2, RK3528_HLG_MAXLUMA, hdrvivid_data->hlg_maxluma);
		vop2_writel(vop2, RK3528_HLG_R_TM_LIN2NON, hdrvivid_data->hlg_r_tm_lin2non);

		vop2_writel(vop2, RK3528_HDR_CSC_COE00_01, hdrvivid_data->hdr_csc_coe00_01);
		vop2_writel(vop2, RK3528_HDR_CSC_COE02_10, hdrvivid_data->hdr_csc_coe02_10);
		vop2_writel(vop2, RK3528_HDR_CSC_COE11_12, hdrvivid_data->hdr_csc_coe11_12);
		vop2_writel(vop2, RK3528_HDR_CSC_COE20_21, hdrvivid_data->hdr_csc_coe20_21);
		vop2_writel(vop2, RK3528_HDR_CSC_COE22, hdrvivid_data->hdr_csc_coe22);

		for (i = 0; i < RK_HDRVIVID_TONE_SCA_AXI_TAB_LENGTH; i++)
			*tone_lut_kvaddr++ = hdrvivid_data->tone_sca_axi_tab[i];

		for (i = 0; i < RK_HDRVIVID_GAMMA_CURVE_LENGTH; i++)
			vop2_writel(vop2, RK3528_HDRGAMMA_CURVE + i * 4,
				    hdrvivid_data->hdrgamma_curve[i]);

		for (i = 0; i < RK_HDRVIVID_GAMMA_MDFVALUE_LENGTH; i++)
			vop2_writel(vop2, RK3528_HDRGAMMA_MDFVALUE + i * 4,
				    hdrvivid_data->hdrgamma_mdfvalue[i]);
	} else if (hdr_data) {
		/* For rk3538/rk3572 */
		vop2_writel(vop2, RK3528_HDRVIVID_CTRL, hdr_data->hdrvivid_ctrl);

		VOP_MODULE_SET(vop2, vp, hdr10_en, vp->hdr_en);
		if (vp->hdr_en) {
			VOP_MODULE_SET(vop2, vp, hdrvivid_en, (hdr_mode == HDR_BYPASS) ? 0 : 1);
			VOP_MODULE_SET(vop2, vp, hdrvivid_path_mode,
				(hdr_mode == HDR102SDR) ? PQHDR2SDR_WITH_DYNAMIC : hdr_mode);
			VOP_MODULE_SET(vop2, vp, hdrvivid_bypass_en,
				       (hdr_mode == HDR_BYPASS) ? 1 : 0);
		} else {
			VOP_MODULE_SET(vop2, vp, hdrvivid_en, 0);
		}

		vop2_writel(vop2, RK3528_HDR_PQ_GAMMA, hdr_data->hdr_pq_gamma);
		vop2_writel(vop2, RK3528_HLG_RFIX_SCALEFAC, hdr_data->hlg_rfix_scalefac);
		vop2_writel(vop2, RK3528_HLG_MAXLUMA, hdr_data->hlg_maxluma);
		vop2_writel(vop2, RK3528_HLG_R_TM_LIN2NON, hdr_data->hlg_r_tm_lin2non);

		vop2_writel(vop2, RK3528_HDR_CSC_COE00_01, hdr_data->hdr_csc_coe00_01);
		vop2_writel(vop2, RK3528_HDR_CSC_COE02_10, hdr_data->hdr_csc_coe02_10);
		vop2_writel(vop2, RK3528_HDR_CSC_COE11_12, hdr_data->hdr_csc_coe11_12);
		vop2_writel(vop2, RK3528_HDR_CSC_COE20_21, hdr_data->hdr_csc_coe20_21);
		vop2_writel(vop2, RK3528_HDR_CSC_COE22, hdr_data->hdr_csc_coe22);

		for (i = 0; i < RK_HDRVIVID_GAMMA_CURVE_LENGTH; i++)
			vop2_writel(vop2, RK3528_HDRGAMMA_CURVE + i * 4,
				    hdr_data->hdrgamma_curve[i]);

		for (i = 0; i < RK_HDRVIVID_GAMMA_MDFVALUE_LENGTH; i++)
			vop2_writel(vop2, RK3528_HDRGAMMA_MDFVALUE + i * 4,
				hdr_data->hdrgamma_mdfvalue[i]);

		for (i = 0; i < RK_HDRVIVID_TONE_SCA_TAB_LENGTH; i++)
			*tone_lut_kvaddr++ = hdr_data->tone_sca_axi_tab[i];

		VOP_MODULE_SET(vop2, vp, hdr10_layer_sel, layer);
	}

	VOP_MODULE_SET(vop2, vp, lut_dma_rid, vp->lut_dma_rid - vp->id);
	VOP_MODULE_SET(vop2, vp, hdr_lut_mode, 1);
	VOP_MODULE_SET64(vop2, vp, hdr_lut_mst, tone_lut_mst);
	VOP_MODULE_SET(vop2, vp, hdr_lut_update_en, 1);
	VOP_CTRL_SET(vop2, lut_dma_en, 1);

	if (adapt_mode == HDRVIVID_RX_MODE)
		vop3_setup_dynamic_metadata_for_emp(vp, hdrvivid_dynamic_metadata,
						    RK_HDRVIVID_DYNAMIC_METADATA_LENGTH);

	/*
	 * VP hdr type initial value is according to vcstate->eotf
	 * which comes from display interface. Different hdr types
	 * may use the same eotf such as hdr10+ bypass, hdr10 bypass
	 * or hdr10+ to hdr10 are all use ST2084 eotf, so a more detailed
	 * assessment will be needed based on the actual situation.
	 */
	if (adapt_mode)
		vcstate->hdr_type = HDR_HDRVIVID;

	if (hdr_format == HDR_HDR10PLUS && hdr_mode == HDR_BYPASS)
		vcstate->hdr_type = HDR_HDR10PLUS;
}

static void vop3_setup_dynamic_hdr(struct vop2_video_port *vp, uint8_t win_phys_id)
{
	struct drm_crtc_state *cstate = vp->rockchip_crtc.crtc.state;
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(cstate);
	struct vop2 *vop2 = vp->vop2;
	struct hdr_extend *hdr_data;
	uint32_t hdr_format;

	VOP_CTRL_SET(vop2, metadata_lut_en, 0);

	/* If hdr extend data is null, exit hdr mode */
	if (!vcstate->hdr_ext_data || vp->bypass_mode) {
		vop3_disable_dynamic_hdr(vp, win_phys_id);
		return;
	}

	hdr_data = (struct hdr_extend *)vcstate->hdr_ext_data->data;
	hdr_format = hdr_data->hdr_type & RK_HDR_TYPE_MASK;

	switch (hdr_format) {
	case HDR_NONE:
	case HDR_HDR10:
	case HDR_HLGSTATIC:
	case HDR_HDRVIVID:
	case HDR_HDR10PLUS:
		/*
		 * hdr module support hdr10, hdr10+, hlg, vividhdr
		 * sdr2hdr module support hdrnone for sdr2hdr
		 */
		vop3_setup_hdr_data(vp, win_phys_id, 0);
		break;
	default:
		DRM_DEBUG("unsupprot hdr format:%u\n", hdr_format);
		break;
	}
}

static void vop2_setup_hdr_dovi(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct dovi_regs *dovi_data;
	struct hdr_extend *hdr_data;

	if (!vop2_data->dovi->nr_dovi_cores || !vcstate || !vcstate->hdr_ext_data)
		return;

	hdr_data = (struct hdr_extend *)vcstate->hdr_ext_data->data;
	if (!hdr_data || hdr_data->hdr_type != HDR_DOVI)
		return;

	dovi_data = &hdr_data->dovi_data;
	if (dovi_data->input_mode == HDR_DOVI)
		vp->dovi_hdr_in = true;
	else
		vp->dovi_hdr_in = false;
}

static void vop2_setup_hdr10(struct vop2_video_port *vp, uint8_t win_phys_id)
{
	struct vop2 *vop2 = vp->vop2;
	struct vop2_win *win = vop2_find_win_by_phys_id(vop2, win_phys_id);
	struct drm_plane *plane = &win->base;
	struct drm_plane_state *pstate;
	struct drm_crtc_state *cstate = vp->rockchip_crtc.crtc.state;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	const struct vop_hdr_table *hdr_table = vp_data->hdr_table;
	struct rockchip_crtc_state *vcstate;
	struct vop2_plane_state *vpstate;
	uint32_t lut_mode = VOP2_HDR_LUT_MODE_AHB;
	uint32_t sdr2hdr_r2r_mode = 0;
	bool hdr_en = 0;
	bool hdr2sdr_en = 0;
	bool sdr2hdr_en = 0;
	bool sdr2hdr_tf = 0;
	bool hdr2sdr_tf_update = 1;
	bool sdr2hdr_tf_update = 1;
	unsigned long win_mask = vp->win_mask;
	int phys_id;
	bool have_sdr_layer = false;

	/*
	 * Check whether this video port support hdr or not
	 */
	if (!hdr_table)
		return;

	/*
	 * right vp share the same crtc/plane state in splice mode
	 */
	if (vp->splice_mode_right) {
		vcstate = to_rockchip_crtc_state(vp->left_vp->rockchip_crtc.crtc.state);
		pstate = win->left_win->base.state;
	} else {
		vcstate = to_rockchip_crtc_state(cstate);
		pstate = plane->state;
	}

	vpstate = to_vop2_plane_state(pstate);

	/*
	 * HDR video plane input
	 */
	if (vpstate->eotf == HDMI_EOTF_SMPTE_ST2084)
		hdr_en = 1;

	vp->hdr_en = hdr_en;
	vp->hdr_in = hdr_en;
	vp->hdr_out = (vcstate->eotf == HDMI_EOTF_SMPTE_ST2084) ? true : false;

	/*
	 * only laryer0 support hdr2sdr
	 * if we have more than one active win attached to the video port,
	 * the other attached win must for ui, and should do sdr2hdr.
	 *
	 */
	if (vp->hdr_in && !vp->hdr_out)
		hdr2sdr_en = 1;
	vpstate->hdr_in = hdr_en;
	vpstate->hdr2sdr_en = hdr2sdr_en;

	/*
	 * To confirm whether need to enable sdr2hdr.
	 */
	for_each_set_bit(phys_id, &win_mask, ROCKCHIP_MAX_LAYER) {
		win = vop2_find_win_by_phys_id(vop2, phys_id);
		if (vp->splice_mode_right) {
			if (win->left_win)
				pstate = win->left_win->base.state;
			else
				pstate = NULL; /* this win is not activated */
		} else {
			pstate = win->base.state;
		}

		vpstate = pstate ? to_vop2_plane_state(pstate) : NULL;

		if (!vop2_plane_active(pstate))
			continue;

		if (vpstate->eotf != HDMI_EOTF_SMPTE_ST2084) {
			have_sdr_layer = true;
			break;
		}
	}

	if (have_sdr_layer && vp->hdr_out) {
		sdr2hdr_en = 1;
		sdr2hdr_r2r_mode = BT709_TO_BT2020;
		sdr2hdr_tf = SDR2HDR_FOR_HDR;
	}
	vp->sdr2hdr_en = sdr2hdr_en;

	VOP_MODULE_SET(vop2, vp, hdr10_en, hdr_en);

	if (hdr2sdr_en || sdr2hdr_en) {
		/*
		 * HDR2SDR and SDR2HDR must overlay in yuv color space
		 */
		vcstate->yuv_overlay = false;
		VOP_MODULE_SET(vop2, vp, hdr_lut_mode, lut_mode);
	}

	if (hdr2sdr_en) {
		if (hdr2sdr_tf_update)
			vop2_load_hdr2sdr_table(vp);
		VOP_MODULE_SET(vop2, vp, hdr2sdr_src_min, hdr_table->hdr2sdr_src_range_min);
		VOP_MODULE_SET(vop2, vp, hdr2sdr_src_max, hdr_table->hdr2sdr_src_range_max);
		VOP_MODULE_SET(vop2, vp, hdr2sdr_normfaceetf, hdr_table->hdr2sdr_normfaceetf);
		VOP_MODULE_SET(vop2, vp, hdr2sdr_dst_min, hdr_table->hdr2sdr_dst_range_min);
		VOP_MODULE_SET(vop2, vp, hdr2sdr_dst_max, hdr_table->hdr2sdr_dst_range_max);
		VOP_MODULE_SET(vop2, vp, hdr2sdr_normfacgamma, hdr_table->hdr2sdr_normfacgamma);
	}
	VOP_MODULE_SET(vop2, vp, hdr2sdr_en, hdr2sdr_en);
	VOP_MODULE_SET(vop2, vp, hdr2sdr_bypass_en, !hdr2sdr_en);

	if (sdr2hdr_en) {
		if (sdr2hdr_tf_update)
			vop2_load_sdr2hdr_table(vp, sdr2hdr_tf);
		VOP_MODULE_SET(vop2, vp, sdr2hdr_r2r_mode, sdr2hdr_r2r_mode);
	}
	VOP_MODULE_SET(vop2, vp, sdr2hdr_path_en, sdr2hdr_en);
	VOP_MODULE_SET(vop2, vp, sdr2hdr_oetf_en, sdr2hdr_en);
	VOP_MODULE_SET(vop2, vp, sdr2hdr_eotf_en, sdr2hdr_en);
	VOP_MODULE_SET(vop2, vp, sdr2hdr_r2r_en, sdr2hdr_en);
	VOP_MODULE_SET(vop2, vp, sdr2hdr_bypass_en, !sdr2hdr_en);
}

static void vop2_parse_alpha(struct vop2_alpha_config *alpha_config,
			     struct vop2_alpha *alpha)
{
	int src_glb_alpha_en = (alpha_config->src_glb_alpha_value == 0xff) ? 0 : 1;
	int dst_glb_alpha_en = (alpha_config->dst_glb_alpha_value == 0xff) ? 0 : 1;
	int src_color_mode = alpha_config->src_premulti_en ? ALPHA_SRC_PRE_MUL : ALPHA_SRC_NO_PRE_MUL;
	int dst_color_mode = alpha_config->dst_premulti_en ? ALPHA_SRC_PRE_MUL : ALPHA_SRC_NO_PRE_MUL;

	alpha->src_color_ctrl.val = 0;
	alpha->dst_color_ctrl.val = 0;
	alpha->src_alpha_ctrl.val = 0;
	alpha->dst_alpha_ctrl.val = 0;

	if (!alpha_config->src_pixel_alpha_en)
		alpha->src_color_ctrl.bits.blend_mode = ALPHA_GLOBAL;
	else if (alpha_config->src_pixel_alpha_en && !src_glb_alpha_en)
		alpha->src_color_ctrl.bits.blend_mode = ALPHA_PER_PIX;
	else
		alpha->src_color_ctrl.bits.blend_mode = ALPHA_PER_PIX_GLOBAL;

	alpha->src_color_ctrl.bits.alpha_en = 1;

	if (alpha->src_color_ctrl.bits.blend_mode == ALPHA_GLOBAL) {
		alpha->src_color_ctrl.bits.color_mode = src_color_mode;
		alpha->src_color_ctrl.bits.factor_mode = SRC_FAC_ALPHA_SRC_GLOBAL;
	} else if (alpha->src_color_ctrl.bits.blend_mode == ALPHA_PER_PIX) {
		alpha->src_color_ctrl.bits.color_mode = src_color_mode;
		alpha->src_color_ctrl.bits.factor_mode = SRC_FAC_ALPHA_ONE;
	} else {
		alpha->src_color_ctrl.bits.color_mode = ALPHA_SRC_PRE_MUL;
		alpha->src_color_ctrl.bits.factor_mode = SRC_FAC_ALPHA_SRC_GLOBAL;
	}
	alpha->src_color_ctrl.bits.glb_alpha = alpha_config->src_glb_alpha_value;
	alpha->src_color_ctrl.bits.alpha_mode = ALPHA_STRAIGHT;
	alpha->src_color_ctrl.bits.alpha_cal_mode = ALPHA_SATURATION;

	alpha->dst_color_ctrl.bits.alpha_mode = ALPHA_STRAIGHT;
	alpha->dst_color_ctrl.bits.alpha_cal_mode = ALPHA_SATURATION;
	alpha->dst_color_ctrl.bits.blend_mode = ALPHA_GLOBAL;
	alpha->dst_color_ctrl.bits.glb_alpha = alpha_config->dst_glb_alpha_value;
	alpha->dst_color_ctrl.bits.color_mode = dst_color_mode;
	alpha->dst_color_ctrl.bits.factor_mode = ALPHA_SRC_INVERSE;

	alpha->src_alpha_ctrl.bits.alpha_mode = ALPHA_STRAIGHT;
	alpha->src_alpha_ctrl.bits.blend_mode = alpha->src_color_ctrl.bits.blend_mode;
	alpha->src_alpha_ctrl.bits.alpha_cal_mode = ALPHA_SATURATION;
	alpha->src_alpha_ctrl.bits.factor_mode = ALPHA_ONE;

	alpha->dst_alpha_ctrl.bits.alpha_mode = ALPHA_STRAIGHT;
	if (alpha_config->dst_pixel_alpha_en && dst_glb_alpha_en)
		alpha->dst_alpha_ctrl.bits.blend_mode = ALPHA_PER_PIX_GLOBAL;
	else if (alpha_config->dst_pixel_alpha_en && !dst_glb_alpha_en)
		alpha->dst_alpha_ctrl.bits.blend_mode = ALPHA_PER_PIX;
	else
		alpha->dst_alpha_ctrl.bits.blend_mode = ALPHA_GLOBAL;
	alpha->dst_alpha_ctrl.bits.alpha_cal_mode = ALPHA_NO_SATURATION;
	alpha->dst_alpha_ctrl.bits.factor_mode = ALPHA_SRC_INVERSE;
}

static inline void vop2_write_alpha_ctrl(struct vop2 *vop2,
					 u32 src_color_off, u32 dst_color_off,
					 u32 src_alpha_off, u32 dst_alpha_off,
					 const struct vop2_alpha *alpha)
{
	vop2_writel(vop2, src_color_off, alpha->src_color_ctrl.val);
	vop2_writel(vop2, dst_color_off, alpha->dst_color_ctrl.val);
	vop2_writel(vop2, src_alpha_off, alpha->src_alpha_ctrl.val);
	vop2_writel(vop2, dst_alpha_off, alpha->dst_alpha_ctrl.val);
}

static int vop2_find_start_mixer_id_for_vp(struct vop2 *vop2, uint8_t port_id)
{
	struct vop2_video_port *vp;
	int used_layer = 0;
	int i;

	for (i = 0; i < port_id; i++) {
		vp = &vop2->vps[i];
		used_layer += hweight32(vp->win_mask);
	}

	return used_layer;
}

/*
 * src: top layer
 * dst: bottom layer.
 * Cluster mixer default use win1 as top layer
 */
static void vop2_setup_cluster_alpha(struct vop2 *vop2, struct vop2_cluster *cluster)
{
	uint32_t src_color_ctrl_offset = cluster->main->regs->cluster->src_color_ctrl.offset;
	uint32_t dst_color_ctrl_offset = cluster->main->regs->cluster->dst_color_ctrl.offset;
	uint32_t src_alpha_ctrl_offset = cluster->main->regs->cluster->src_alpha_ctrl.offset;
	uint32_t dst_alpha_ctrl_offset = cluster->main->regs->cluster->dst_alpha_ctrl.offset;
	struct drm_framebuffer *fb;
	struct vop2_alpha_config alpha_config;
	struct vop2_alpha alpha;
	struct vop2_win *main_win = cluster->main;
	struct vop2_win *sub_win = cluster->sub;
	struct drm_plane *plane;
	struct vop2_plane_state *main_vpstate;
	struct vop2_plane_state *sub_vpstate;
	struct vop2_plane_state *top_win_vpstate;
	struct vop2_plane_state *bottom_win_vpstate;
	bool src_pixel_alpha_en = false, dst_pixel_alpha_en = false;
	u16 src_glb_alpha_val = 0xff, dst_glb_alpha_val = 0xff;
	bool src_win_premulti_en = true, dst_win_premulti_en = true;
	bool swap = false;

	if (!sub_win) {
		/* At one win mode, win0 is dst/bottom win, and win1 is a all zero src/top win */

		/*
		 * right cluster share the same plane state in splice mode
		 */
		if (cluster->splice_mode)
			plane = &main_win->left_win->base;
		else
			plane = &main_win->base;

		top_win_vpstate = NULL;
		bottom_win_vpstate = to_vop2_plane_state(plane->state);
		src_glb_alpha_val = 0;
		dst_glb_alpha_val = bottom_win_vpstate->global_alpha;
	} else {
		plane = &sub_win->base;
		sub_vpstate = to_vop2_plane_state(plane->state);
		plane = &main_win->base;
		main_vpstate = to_vop2_plane_state(plane->state);
		if (main_vpstate->zpos > sub_vpstate->zpos) {
			swap = 1;
			top_win_vpstate = main_vpstate;
			bottom_win_vpstate = sub_vpstate;
		} else {
			swap = 0;
			top_win_vpstate = sub_vpstate;
			bottom_win_vpstate = main_vpstate;
		}
		src_glb_alpha_val = top_win_vpstate->global_alpha;
		dst_glb_alpha_val = bottom_win_vpstate->global_alpha;
	}

	if (top_win_vpstate) {
		fb = top_win_vpstate->base.fb;
		if (!fb)
			return;
		if (top_win_vpstate->base.pixel_blend_mode == DRM_MODE_BLEND_PREMULTI ||
		    top_win_vpstate->base.pixel_blend_mode == DRM_MODE_BLEND_PIXEL_NONE)
			src_win_premulti_en = true;
		else
			src_win_premulti_en = false;
		src_pixel_alpha_en = is_alpha_support(fb->format->format);
	}
	fb = bottom_win_vpstate->base.fb;
	if (!fb)
		return;
	dst_pixel_alpha_en = is_alpha_support(fb->format->format);

	if (bottom_win_vpstate->base.pixel_blend_mode == DRM_MODE_BLEND_PREMULTI ||
	    bottom_win_vpstate->base.pixel_blend_mode == DRM_MODE_BLEND_PIXEL_NONE)
		dst_win_premulti_en = true;
	else
		dst_win_premulti_en = false;

	alpha_config.src_premulti_en = src_win_premulti_en;
	/* Cluster dst color need todo Cd * Ad0 and become premulti alpha data to next mix */
	alpha_config.dst_premulti_en = false;/* always transfer to premulti alpha */
	alpha_config.src_pixel_alpha_en = src_pixel_alpha_en;
	alpha_config.dst_pixel_alpha_en = dst_pixel_alpha_en; /* alpha value need transfer to next mix */
	alpha_config.src_glb_alpha_value = src_glb_alpha_val;
	alpha_config.dst_glb_alpha_value = dst_glb_alpha_val;
	vop2_parse_alpha(&alpha_config, &alpha);

	/* non premulti pixel alpha and global need to do Cd * Ad0, Ad0 = pixel * global >> 8 */
	if (!dst_win_premulti_en && dst_pixel_alpha_en)
		alpha.dst_color_ctrl.bits.blend_mode = ALPHA_PER_PIX_GLOBAL;
	else/* global need to do Cd * Ad0, Ad0 = global */
		alpha.dst_color_ctrl.bits.blend_mode = ALPHA_GLOBAL;

	alpha.src_color_ctrl.bits.src_dst_swap = swap;
	vop2_write_alpha_ctrl(vop2, src_color_ctrl_offset, dst_color_ctrl_offset,
			      src_alpha_ctrl_offset, dst_alpha_ctrl_offset, &alpha);
}

static void vop2_setup_alpha(struct vop2_video_port *vp,
			     const struct vop2_zpos *vop2_zpos)
{
	struct vop2 *vop2 = vp->vop2;
	uint32_t src_color_ctrl_offset = vop2->data->ctrl->src_color_ctrl.offset;
	uint32_t dst_color_ctrl_offset = vop2->data->ctrl->dst_color_ctrl.offset;
	uint32_t src_alpha_ctrl_offset = vop2->data->ctrl->src_alpha_ctrl.offset;
	uint32_t dst_alpha_ctrl_offset = vop2->data->ctrl->dst_alpha_ctrl.offset;
	unsigned long win_mask = vp->win_mask;
	const struct vop2_zpos *zpos;
	struct vop2_plane_state *vpstate;
	struct vop2_alpha_config alpha_config;
	struct vop2_alpha alpha;
	struct vop2_win *win;
	struct drm_plane_state *pstate;
	struct drm_framebuffer *fb;
	int pixel_alpha_en;
	int premulti_en = 1;
	int mixer_id;
	int phys_id;
	uint32_t offset;
	int i, begin_layer = 0;
	bool bottom_layer_alpha_en = false;
	u32 dst_global_alpha = 0xff;

	for_each_set_bit(phys_id, &win_mask, ROCKCHIP_MAX_LAYER) {
		win = vop2_find_win_by_phys_id(vop2, phys_id);
		if (win->splice_mode_right)
			pstate = win->left_win->base.state;
		else
			pstate = win->base.state;

		vpstate = to_vop2_plane_state(pstate);

		if (!vop2_plane_active(pstate))
			continue;

		if (vpstate->zpos == 0 && vpstate->global_alpha != 0xff &&
		    !vop2_cluster_window(win)) {
			/*
			 * If bottom layer have global alpha effect [except cluster layer,
			 * because cluster have deal with bottom layer global alpha value
			 * at cluster mix], bottom layer mix need deal with global alpha.
			 */
			bottom_layer_alpha_en = true;
			dst_global_alpha = vpstate->global_alpha;
			if (pstate->pixel_blend_mode == DRM_MODE_BLEND_PREMULTI ||
			    pstate->pixel_blend_mode == DRM_MODE_BLEND_PIXEL_NONE)
				premulti_en = 1;
			else
				premulti_en = 0;

			break;
		}
	}

	mixer_id = vop2_find_start_mixer_id_for_vp(vop2, vp->id);

	if (vop2->version == VOP_VERSION_RK3588 &&
	    vp->hdr10_at_splice_mode && vp->id == 0)
		mixer_id++;/* fixed path for rk3588: layer1 -> hdr10_1 */

	/*
	 * vp0 begin from mix0, mix0 input is layer0 and layer1, we need to use
	 * layer1 format to config mix0, the layer0 alpha[bottom_layer_alpha_en is true],
	 * will use the following formulas: Cd = Cs + (1 - As) * Cd * Agd to do overlay;
	 * vp1/2/3 layer0 will enter first mix src layer, so we need to init it.
	 *
	 * rk3588 hdr splice mode, vp1 hdr layer will be insert to layer1[vp0],
	 * so we need to ignore layer0 and begin from layer1 to config mix for vp1.
	 */
	if (vp->id == 0 || vp->hdr10_at_splice_mode)
		begin_layer = 1;

	/* dovi core1 base layer and enhance layer no need to do overlay */
	if (vop2_is_dovi_mode(vp))
		begin_layer = 2;

	alpha_config.dst_pixel_alpha_en = true; /* alpha value need transfer to next mix */
	for (i = begin_layer; i < vp->nr_layers; i++) {
		zpos = &vop2_zpos[i];
		win = vop2_find_win_by_phys_id(vop2, zpos->win_phys_id);
		if (win->splice_mode_right)
			pstate = win->left_win->base.state;
		else
			pstate = win->base.state;

		vpstate = to_vop2_plane_state(pstate);
		fb = pstate->fb;
		if (pstate->pixel_blend_mode == DRM_MODE_BLEND_PREMULTI ||
		    pstate->pixel_blend_mode == DRM_MODE_BLEND_PIXEL_NONE)
			premulti_en = 1;
		else
			premulti_en = 0;
		pixel_alpha_en = is_alpha_support(fb->format->format);

		alpha_config.src_premulti_en = premulti_en;
		if (bottom_layer_alpha_en && i == begin_layer && vp->id == 0) {/* Cd = Cs + (1 - As) * Cd * Agd */
			/**
			 * The data from cluster mix is always premultiplied alpha;
			 * cluster layer or esmart layer[premulti_en = 1]
			 *	Cd = Cs + (1 - As) * Cd * Agd
			 * esmart layer[premulti_en = 0]
			 *	Cd = As * Cs + (1 - As) * Cd * Agd
			 **/
			if (vop2_cluster_window(win))
				alpha_config.src_premulti_en = true;
			alpha_config.dst_premulti_en = false;
			alpha_config.src_pixel_alpha_en = pixel_alpha_en;
			alpha_config.src_glb_alpha_value =  vpstate->global_alpha;
			alpha_config.dst_glb_alpha_value = dst_global_alpha;
		} else if (vop2_cluster_window(win)) {/* Mix output data only have pixel alpha */
			/* The data from cluster mix is always premultiplied alpha */
			alpha_config.src_premulti_en = true;
			alpha_config.dst_premulti_en = true;
			alpha_config.src_pixel_alpha_en = true;
			alpha_config.src_glb_alpha_value = 0xff;
			alpha_config.dst_glb_alpha_value = 0xff;
		} else {/* Cd = Cs + (1 - As) * Cd */
			alpha_config.dst_premulti_en = true;
			alpha_config.src_pixel_alpha_en = pixel_alpha_en;
			alpha_config.src_glb_alpha_value =  vpstate->global_alpha;
			alpha_config.dst_glb_alpha_value = 0xff;
		}
		vop2_parse_alpha(&alpha_config, &alpha);

		/*
		 * The first UI enter dovi core2 no need to do alpha blending, but
		 * the alpha value need to transfer to next mix and enter core2.
		 */
		if (vop2_is_dovi_mode(vp) && i == begin_layer)
			alpha.src_color_ctrl.bits.alpha_en = false;

		offset = (mixer_id + i - 1) * 0x10;
		vop2_write_alpha_ctrl(vop2, src_color_ctrl_offset + offset,
				      dst_color_ctrl_offset + offset,
				      src_alpha_ctrl_offset + offset,
				      dst_alpha_ctrl_offset + offset, &alpha);
	}

	if (bottom_layer_alpha_en || vp->hdr_en || (vop2_is_dovi_mode(vp) && vp->nr_layers > 1)) {
		/* Transfer pixel alpha to hdr mix */
		alpha_config.src_premulti_en = premulti_en;
		alpha_config.dst_premulti_en = true;
		alpha_config.src_pixel_alpha_en = true;
		alpha_config.src_glb_alpha_value = 0xff;
		alpha_config.dst_glb_alpha_value = 0xff;
		vop2_parse_alpha(&alpha_config, &alpha);
		if (vop2_is_dovi_mode(vp)) {
			/* dovi core2 output must be no pre mul alpha
			 * color_mode = ALPHA_SRC_NO_PRE_MUL && factor_mode = ALPHA_ONE is
			 * roughly equal to color_mode = ALPHA_SRC_PRE_MUL && factor_mode = ALPHA_NO_SATURATION,
			 * but the secondary is more correctly.
			 */
			alpha.src_color_ctrl.bits.color_mode = ALPHA_SRC_PRE_MUL;
			alpha.src_color_ctrl.bits.factor_mode = ALPHA_SRC_GLOBAL;
			alpha.src_color_ctrl.bits.alpha_cal_mode = ALPHA_NO_SATURATION;
		}

		VOP_MODULE_SET(vop2, vp, hdr_src_color_ctrl,
			       alpha.src_color_ctrl.val);
		VOP_MODULE_SET(vop2, vp, hdr_dst_color_ctrl,
			       alpha.dst_color_ctrl.val);
		VOP_MODULE_SET(vop2, vp, hdr_src_alpha_ctrl,
			       alpha.src_alpha_ctrl.val);
		VOP_MODULE_SET(vop2, vp, hdr_dst_alpha_ctrl,
			       alpha.dst_alpha_ctrl.val);
	} else {
		VOP_MODULE_SET(vop2, vp, hdr_src_color_ctrl, 0);
	}

	/* Transfer pixel alpha value to next mix */
	alpha_config.src_premulti_en = true;
	alpha_config.dst_premulti_en = true;
	alpha_config.src_pixel_alpha_en = false;
	alpha_config.src_glb_alpha_value = 0xff;
	alpha_config.dst_glb_alpha_value = 0xff;
	vop2_parse_alpha(&alpha_config, &alpha);

	for (; i < hweight32(vp->win_mask); i++) {
		offset = (mixer_id + i - 1) * 0x10;

		vop2_write_alpha_ctrl(vop2, src_color_ctrl_offset + offset,
				      dst_color_ctrl_offset + offset,
				      src_alpha_ctrl_offset + offset,
				      dst_alpha_ctrl_offset + offset, &alpha);
	}
}

static void rk3576_extra_alpha(struct vop2_video_port *vp, const struct vop2_zpos *vop2_zpos)
{
	struct vop2 *vop2 = vp->vop2;
	const struct vop3_ovl_regs *ovl_regs = vop2->data->vp[1].ovl_regs;
	uint32_t src_color_ctrl_offset = ovl_regs->layer_mix_regs->src_color_ctrl.offset;
	uint32_t dst_color_ctrl_offset = ovl_regs->layer_mix_regs->dst_color_ctrl.offset;
	uint32_t src_alpha_ctrl_offset = ovl_regs->layer_mix_regs->src_alpha_ctrl.offset;
	uint32_t dst_alpha_ctrl_offset = ovl_regs->layer_mix_regs->dst_alpha_ctrl.offset;
	const struct vop2_zpos *zpos;
	struct vop2_plane_state *vpstate;
	struct vop2_alpha_config alpha_config;
	struct vop2_alpha alpha;
	struct vop2_win *extra_win = NULL, *win;
	struct drm_plane_state *pstate;
	struct drm_framebuffer *fb;
	uint32_t offset;
	int i = 0;

	if (vp->has_extra_layer) {
		const struct vop2_video_port_data *vp_data = &vop2->data->vp[vp->id];

		/* get the extra layer: rk3576: esmart1/3, rk3572: esamrt1/msart1 */
		for (i = 0; i < vp->nr_layers; i++) {
			zpos = &vop2_zpos[i];
			extra_win = vop2_find_win_by_phys_id(vop2, zpos->win_phys_id);
			if (is_extra_layer(vop2, extra_win))
				break;
		}

		/* check other win which zpos is higher than extra_win only can be:
		 * rk3576: esmart1/3, rk3572: esamrt1/msart1/cursor0.
		 */
		for (; i < vp->nr_layers; i++) {
			zpos = &vop2_zpos[i];
			win = vop2_find_win_by_phys_id(vop2, zpos->win_phys_id);
			/* cursor0 on the top of extra layer */
			if (!is_extra_layer(vop2, win) && win->phys_id != ROCKCHIP_VOP2_CURSOR0)
				DRM_ERROR("Only esmart1/3/msart1 can overlay from vp1: %s[%d],extra layer:%s[%d]\n",
					  win->name, win->zpos, extra_win->name, extra_win->zpos);
		}

		if (!extra_win)
			return;
		pstate = extra_win->base.state;
		vpstate = to_vop2_plane_state(pstate);
		fb = pstate->fb;
		if (pstate->pixel_blend_mode == DRM_MODE_BLEND_PREMULTI ||
		    pstate->pixel_blend_mode == DRM_MODE_BLEND_PIXEL_NONE)
			alpha_config.src_premulti_en = 1;
		else
			alpha_config.src_premulti_en = 0;

		alpha_config.dst_pixel_alpha_en = true; /* alpha value need transfer to next mix */
		alpha_config.dst_premulti_en = true;
		alpha_config.src_pixel_alpha_en = is_alpha_support(fb->format->format);
		alpha_config.src_glb_alpha_value =  vpstate->global_alpha;
		alpha_config.dst_glb_alpha_value = 0xff;
		vop2_parse_alpha(&alpha_config, &alpha);

		/* config vp1 overlay alpha */
		for (i = 1; i < vop2->data->nr_layers; i++) {
			offset = (i - 1) * 0x10;
			vop2_write_alpha_ctrl(vop2, src_color_ctrl_offset + offset,
					      dst_color_ctrl_offset + offset,
					      src_alpha_ctrl_offset + offset,
					      dst_alpha_ctrl_offset + offset, &alpha);
		}

		/* config vp0 extra alpha */
		ovl_regs = vop2->data->vp[0].ovl_regs;
		src_color_ctrl_offset = ovl_regs->extra_mix_regs->src_color_ctrl.offset;
		dst_color_ctrl_offset = ovl_regs->extra_mix_regs->dst_color_ctrl.offset;
		src_alpha_ctrl_offset = ovl_regs->extra_mix_regs->src_alpha_ctrl.offset;
		dst_alpha_ctrl_offset = ovl_regs->extra_mix_regs->dst_alpha_ctrl.offset;

		vop2_write_alpha_ctrl(vop2, src_color_ctrl_offset,
				      dst_color_ctrl_offset,
				      src_alpha_ctrl_offset,
				      dst_alpha_ctrl_offset, &alpha);

		if (vp_data->feature & VOP_FEATURE_HW_CURSOR) {
			ovl_regs = vop2->data->vp[1].ovl_regs;

			src_color_ctrl_offset = ovl_regs->cursor_mix_regs->src_color_ctrl.offset;
			dst_color_ctrl_offset = ovl_regs->cursor_mix_regs->dst_color_ctrl.offset;
			src_alpha_ctrl_offset = ovl_regs->cursor_mix_regs->src_alpha_ctrl.offset;
			dst_alpha_ctrl_offset = ovl_regs->cursor_mix_regs->dst_alpha_ctrl.offset;

			alpha_config.src_premulti_en = true;
			alpha_config.dst_premulti_en = true;
			alpha_config.src_pixel_alpha_en = false;
			alpha_config.dst_pixel_alpha_en = true;
			alpha_config.src_glb_alpha_value = 0xff;
			alpha_config.dst_glb_alpha_value = 0xff;
			vop2_parse_alpha(&alpha_config, &alpha);

			vop2_write_alpha_ctrl(vop2, src_color_ctrl_offset,
					      dst_color_ctrl_offset,
					      src_alpha_ctrl_offset,
					      dst_alpha_ctrl_offset, &alpha);
		}

		VOP_MODULE_SET(vop2, vp, port_extra_en, 1);/* enable port0_extra_alpha_en */
	} else {
		/* alpha value need transfer to next mix, and the data from last mix is at bottom layer */
		alpha_config.src_premulti_en = true;
		alpha_config.dst_premulti_en = true;
		alpha_config.src_pixel_alpha_en = false;
		alpha_config.dst_pixel_alpha_en = true;
		alpha_config.src_glb_alpha_value =  0xff;
		alpha_config.dst_glb_alpha_value = 0xff;
		vop2_parse_alpha(&alpha_config, &alpha);

		/* config vp0 extra alpha */
		ovl_regs = vop2->data->vp[0].ovl_regs;
		src_color_ctrl_offset = ovl_regs->extra_mix_regs->src_color_ctrl.offset;
		dst_color_ctrl_offset = ovl_regs->extra_mix_regs->dst_color_ctrl.offset;
		src_alpha_ctrl_offset = ovl_regs->extra_mix_regs->src_alpha_ctrl.offset;
		dst_alpha_ctrl_offset = ovl_regs->extra_mix_regs->dst_alpha_ctrl.offset;

		vop2_write_alpha_ctrl(vop2, src_color_ctrl_offset,
				      dst_color_ctrl_offset,
				      src_alpha_ctrl_offset,
				      dst_alpha_ctrl_offset, &alpha);
		VOP_MODULE_SET(vop2, vp, port_extra_en, 0);/* disable port0_extra_alpha_en */
	}
}

static void rk3572_cursor_alpha(struct vop2_video_port *vp,
				const struct vop2_zpos *vop2_zpos)
{
	struct vop2 *vop2 = vp->vop2;
	const struct vop3_ovl_regs *ovl_regs = vop2->data->vp[vp->id].ovl_regs;
	uint32_t src_color_ctrl_offset = ovl_regs->cursor_mix_regs->src_color_ctrl.offset;
	uint32_t dst_color_ctrl_offset = ovl_regs->cursor_mix_regs->dst_color_ctrl.offset;
	uint32_t src_alpha_ctrl_offset = ovl_regs->cursor_mix_regs->src_alpha_ctrl.offset;
	uint32_t dst_alpha_ctrl_offset = ovl_regs->cursor_mix_regs->dst_alpha_ctrl.offset;
	const struct vop2_zpos *zpos;
	struct vop2_plane_state *vpstate;
	struct vop2_alpha_config alpha_config;
	struct vop2_alpha alpha;
	struct vop2_win *win;
	struct drm_plane_state *pstate;
	struct drm_framebuffer *fb;
	int premulti_en = 1;
	int pixel_alpha_en = 1;
	int i = 0;

	for (i = 0; i < vp->nr_layers; i++) {
		zpos = &vop2_zpos[i];
		win = vop2_find_win_by_phys_id(vop2, zpos->win_phys_id);
		if (win && vop2_cursor_window(win) && (i != vp->nr_layers - 1)) {
			DRM_ERROR("Cursor must at the top layer\n");
			return;
		}
	}

	zpos = &vop2_zpos[vp->nr_layers - 1];/* top layer */
	win = vop2_find_win_by_phys_id(vop2, zpos->win_phys_id);
	if (win && vop2_cursor_window(win)) {
		pstate = win->base.state;
		vpstate = to_vop2_plane_state(pstate);
		fb = pstate->fb;
		if (pstate->pixel_blend_mode == DRM_MODE_BLEND_PREMULTI ||
		    pstate->pixel_blend_mode == DRM_MODE_BLEND_PIXEL_NONE)
			premulti_en = 1;
		else
			premulti_en = 0;
		pixel_alpha_en = is_alpha_support(fb->format->format);

		alpha_config.src_premulti_en = premulti_en;
		alpha_config.dst_premulti_en = true;
		alpha_config.src_pixel_alpha_en = pixel_alpha_en;
		alpha_config.dst_pixel_alpha_en = true;
		alpha_config.src_glb_alpha_value = vpstate->global_alpha;
		alpha_config.dst_glb_alpha_value = 0xff;
	} else {
		alpha_config.src_premulti_en = true;
		alpha_config.dst_premulti_en = true;
		alpha_config.src_pixel_alpha_en = false;
		alpha_config.dst_pixel_alpha_en = true;
		alpha_config.src_glb_alpha_value = 0xff;
		alpha_config.dst_glb_alpha_value = 0xff;
	}
	vop2_parse_alpha(&alpha_config, &alpha);

	vop2_write_alpha_ctrl(vop2, src_color_ctrl_offset,
			      dst_color_ctrl_offset,
			      src_alpha_ctrl_offset,
			      dst_alpha_ctrl_offset, &alpha);
}

static void rk3572_cgc_alpha(struct vop2_video_port *vp,
			     const struct vop2_zpos *vop2_zpos)
{
	struct vop2 *vop2 = vp->vop2;
	const struct vop3_ovl_regs *ovl_regs = vop2->data->vp[vp->id].ovl_regs;
	uint32_t src_color_ctrl_offset = ovl_regs->cgc_mix_regs->src_color_ctrl.offset;
	uint32_t dst_color_ctrl_offset = ovl_regs->cgc_mix_regs->dst_color_ctrl.offset;
	uint32_t src_alpha_ctrl_offset = ovl_regs->cgc_mix_regs->src_alpha_ctrl.offset;
	uint32_t dst_alpha_ctrl_offset = ovl_regs->cgc_mix_regs->dst_alpha_ctrl.offset;
	struct vop2_alpha_config alpha_config;
	struct vop2_alpha alpha;
	bool alpha_en = false, premulti_en = true;
	uint32_t global_alpha = 0xff;

	if (vp->hdr_en && vp->cgc_en) {
		const struct vop2_zpos *zpos;
		struct vop2_win *win;
		struct drm_plane_state *pstate;
		struct drm_framebuffer *fb;
		struct vop2_plane_state *vpstate;

		zpos = &vop2_zpos[1];
		win = vop2_find_win_by_phys_id(vop2, zpos->win_phys_id);
		pstate = win->base.state;
		vpstate = to_vop2_plane_state(pstate);
		fb = pstate->fb;
		if (pstate->pixel_blend_mode == DRM_MODE_BLEND_PREMULTI ||
		    pstate->pixel_blend_mode == DRM_MODE_BLEND_PIXEL_NONE)
			premulti_en = true;
		else
			premulti_en = false;

		alpha_en = fb->format->has_alpha || vop2_cluster_window(win);
		global_alpha = vpstate->global_alpha;
	}

	alpha_config.src_premulti_en = premulti_en;
	alpha_config.dst_premulti_en = true;
	alpha_config.src_pixel_alpha_en = alpha_en;
	alpha_config.dst_pixel_alpha_en = false;
	alpha_config.src_glb_alpha_value = global_alpha;
	alpha_config.dst_glb_alpha_value = 0xff;
	vop2_parse_alpha(&alpha_config, &alpha);

	vop2_write_alpha_ctrl(vop2, src_color_ctrl_offset,
			      dst_color_ctrl_offset,
			      src_alpha_ctrl_offset,
			      dst_alpha_ctrl_offset, &alpha);
}

static void vop3_setup_alpha(struct vop2_video_port *vp,
			     const struct vop2_zpos *vop2_zpos)
{
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_video_port_data *vp_data = &vop2->data->vp[vp->id];
	const struct vop3_ovl_regs *ovl_regs = vop2->data->vp[vp->id].ovl_regs;
	uint32_t src_color_ctrl_offset = ovl_regs->layer_mix_regs->src_color_ctrl.offset;
	uint32_t dst_color_ctrl_offset = ovl_regs->layer_mix_regs->dst_color_ctrl.offset;
	uint32_t src_alpha_ctrl_offset = ovl_regs->layer_mix_regs->src_alpha_ctrl.offset;
	uint32_t dst_alpha_ctrl_offset = ovl_regs->layer_mix_regs->dst_alpha_ctrl.offset;
	const struct vop2_zpos *zpos;
	struct vop2_plane_state *vpstate;
	struct vop2_alpha_config alpha_config;
	union vop2_bg_alpha_ctrl bg_alpha_ctrl;
	struct vop2_alpha alpha;
	struct vop2_win *win, *bottom_win;
	struct drm_plane_state *pstate;
	struct drm_framebuffer *fb;
	int pixel_alpha_en;
	int premulti_en = 1, bottom_layer_premulti_en = 1;
	uint32_t offset;
	int i;
	bool bottom_layer_alpha_en = false;
	bool bottom_layer_pixel_alpha_en = false;
	bool bottom_layer_global_alpha_en = false;
	u32 bottom_layer_global_alpha = 0xff;
	uint8_t cursor_mix = 0;
	uint8_t nr_layers;

	zpos = &vop2_zpos[0];
	win = vop2_find_win_by_phys_id(vop2, zpos->win_phys_id);
	pstate = win->base.state;
	vpstate = to_vop2_plane_state(pstate);
	fb = pstate->fb;
	bottom_layer_pixel_alpha_en = fb->format->has_alpha || vop2_cluster_window(win);
	bottom_layer_global_alpha_en = vpstate->global_alpha != 0xff;
	bottom_layer_alpha_en = bottom_layer_pixel_alpha_en || bottom_layer_global_alpha_en;

	if (bottom_layer_alpha_en) {
		/* bottom layer alpha need to be dealt at hdr mix or bg mix */
		if (!vop2_cluster_window(win))
			bottom_layer_global_alpha = vpstate->global_alpha;
		if (pstate->pixel_blend_mode == DRM_MODE_BLEND_PREMULTI ||
		    pstate->pixel_blend_mode == DRM_MODE_BLEND_PIXEL_NONE)
			bottom_layer_premulti_en = 1;
		else
			bottom_layer_premulti_en = 0;
	}
	bottom_win = win;
	if (vp_data->feature & VOP_FEATURE_HW_CURSOR) {
		zpos = &vop2_zpos[vp->nr_layers - 1];/* top layer */
		win = vop2_find_win_by_phys_id(vop2, zpos->win_phys_id);
		if (vop2_cursor_window(win))
			cursor_mix = 1;
	}

	alpha_config.dst_pixel_alpha_en = true; /* alpha value need transfer to next mix */
	/*
	 * The cursor layer always stays on top of all other layers. No matter
	 * how many layers there are or whether all layer-mix paths are in use,
	 * the cursor mix is applied last.
	 */
	nr_layers = vp->nr_layers - cursor_mix;
	for (i = 1; i < nr_layers; i++) {
		zpos = &vop2_zpos[i];
		win = vop2_find_win_by_phys_id(vop2, zpos->win_phys_id);
		pstate = win->base.state;
		vpstate = to_vop2_plane_state(pstate);
		fb = pstate->fb;
		if (pstate->pixel_blend_mode == DRM_MODE_BLEND_PREMULTI ||
		    pstate->pixel_blend_mode == DRM_MODE_BLEND_PIXEL_NONE)
			premulti_en = 1;
		else
			premulti_en = 0;
		pixel_alpha_en = is_alpha_support(fb->format->format);

		alpha_config.src_premulti_en = premulti_en;
		if (i == 1) {
			/* The src data from cluster mix is always premulti pixel-alpha,
			 * cluster global alpha is dealt by cluter mix and change to pixel alpha,
			 * transfer to layer0 mix. so layer0 src global alpha is 0xff;
			 * The src data from esmart may be [pixel alpha] * [global * alpha].
			 *
			 * The dst data from cluster mix is always premulti pixel-alpha,
			 * The dst data from esmart, non premulti pixel alpha and global need to do
			 * Cd * Ad0, and transfer premulti pixel alpha data to next mix.
			 */
			if (vop2_cluster_window(win)) {
				alpha_config.src_premulti_en = true;
				alpha_config.src_glb_alpha_value = 0xff;
			} else {
				alpha_config.src_premulti_en = premulti_en;
				alpha_config.src_glb_alpha_value = vpstate->global_alpha;
			}
			alpha_config.src_pixel_alpha_en = pixel_alpha_en;

			if (vop2_cluster_window(bottom_win)) {
				alpha_config.dst_premulti_en = true;
				alpha_config.dst_glb_alpha_value = 0xff;
			} else {
				/*
				 * layer0 dst color need todo Cd * Ad0 and become
				 * premulti alpha data to next mix
				 */
				alpha_config.dst_premulti_en = false;
				alpha_config.dst_glb_alpha_value = bottom_layer_global_alpha;
			}
		} else if (vop2_cluster_window(win)) {
			/* The data from cluster mix is always premultiplied pixel alpha data */
			alpha_config.src_premulti_en = true;
			alpha_config.dst_premulti_en = true;
			alpha_config.src_pixel_alpha_en = true;
			alpha_config.src_glb_alpha_value = 0xff;
			alpha_config.dst_glb_alpha_value = 0xff;
		} else {/* Cd = Cs + (1 - As) * Cd */
			alpha_config.dst_premulti_en = true;
			alpha_config.src_pixel_alpha_en = pixel_alpha_en;
			alpha_config.src_glb_alpha_value =  vpstate->global_alpha;
			alpha_config.dst_glb_alpha_value = 0xff;
		}
		vop2_parse_alpha(&alpha_config, &alpha);

		if (i == 1) {
			/*
			 * non premulti pixel alpha and global need to do Cd * Ad0,
			 * Ad0 = pixel * global >> 8
			 */
			if (bottom_layer_pixel_alpha_en == true && bottom_layer_premulti_en == false)
				alpha.dst_color_ctrl.bits.blend_mode = ALPHA_PER_PIX_GLOBAL;
			else/* global need to do Cd * Ad0, Ad0 = global */
				alpha.dst_color_ctrl.bits.blend_mode = ALPHA_GLOBAL;
		}

		offset = (i - 1) * 0x10;
		vop2_write_alpha_ctrl(vop2, src_color_ctrl_offset + offset,
				      dst_color_ctrl_offset + offset,
				      src_alpha_ctrl_offset + offset,
				      dst_alpha_ctrl_offset + offset, &alpha);
	}

	/* To deal with bottom_layer_global_alpha when only have one esmart layer at
	 * bottom layer. And the cluster global alpha is processed by cluster mix.
	 */
	if (vp->nr_layers == 1) {
		zpos = &vop2_zpos[0];
		win = vop2_find_win_by_phys_id(vop2, zpos->win_phys_id);
		if (!vop2_cluster_window(win) && (bottom_layer_global_alpha != 0xff)) {
			alpha_config.src_premulti_en = true;
			alpha_config.dst_premulti_en = false;
			alpha_config.src_pixel_alpha_en = true;
			alpha_config.src_glb_alpha_value = 0xff;
			alpha_config.dst_glb_alpha_value = bottom_layer_global_alpha;
			vop2_parse_alpha(&alpha_config, &alpha);
			offset = (i - 1) * 0x10;
			vop2_write_alpha_ctrl(vop2, src_color_ctrl_offset + offset,
					      dst_color_ctrl_offset + offset,
					      src_alpha_ctrl_offset + offset,
					      dst_alpha_ctrl_offset + offset, &alpha);
			i++;
		}
	}

	/* Transfer pixel alpha value to next mix */
	alpha_config.src_premulti_en = true;
	alpha_config.dst_premulti_en = true;
	alpha_config.src_pixel_alpha_en = false;
	alpha_config.dst_pixel_alpha_en = true;
	alpha_config.src_glb_alpha_value = 0xff;
	alpha_config.dst_glb_alpha_value = 0xff;
	vop2_parse_alpha(&alpha_config, &alpha);

	nr_layers = vop2->data->nr_layers - cursor_mix;
	for (; i < nr_layers; i++) {
		offset = (i - 1) * 0x10;

		vop2_write_alpha_ctrl(vop2, src_color_ctrl_offset + offset,
				      dst_color_ctrl_offset + offset,
				      src_alpha_ctrl_offset + offset,
				      dst_alpha_ctrl_offset + offset, &alpha);
	}

	if (ovl_regs->extra_mix_regs)
		rk3576_extra_alpha(vp, vop2_zpos);

	if (vp_data->feature & VOP_FEATURE_HW_CURSOR)
		rk3572_cursor_alpha(vp, vop2_zpos);

	if (vp_data->feature & VOP_FEATURE_CGC)
		rk3572_cgc_alpha(vp, vop2_zpos);

	if (vp_data->feature & (VOP_FEATURE_HDR10 | VOP_FEATURE_VIVID_HDR)) {
		/* Transfer pixel alpha to hdr mix */
		alpha_config.src_premulti_en = true;
		alpha_config.dst_premulti_en = true;
		alpha_config.src_glb_alpha_value = 0xff;
		alpha_config.dst_glb_alpha_value = 0xff;
		if (bottom_layer_alpha_en || vp->hdr_en || vp->cgc_en)
			alpha_config.src_pixel_alpha_en = true;
		else
			alpha_config.src_pixel_alpha_en = false;
		alpha_config.dst_pixel_alpha_en = false;
		vop2_parse_alpha(&alpha_config, &alpha);

		src_color_ctrl_offset = ovl_regs->hdr_mix_regs->src_color_ctrl.offset;
		dst_color_ctrl_offset = ovl_regs->hdr_mix_regs->dst_color_ctrl.offset;
		src_alpha_ctrl_offset = ovl_regs->hdr_mix_regs->src_alpha_ctrl.offset;
		dst_alpha_ctrl_offset = ovl_regs->hdr_mix_regs->dst_alpha_ctrl.offset;
		vop2_write_alpha_ctrl(vop2, src_color_ctrl_offset,
				      dst_color_ctrl_offset,
				      src_alpha_ctrl_offset,
				      dst_alpha_ctrl_offset, &alpha);
	}

	if (bottom_layer_alpha_en) {
		bool premulti_en = bottom_layer_premulti_en ?
					ALPHA_SRC_PRE_MUL : ALPHA_SRC_NO_PRE_MUL;

		bg_alpha_ctrl.bits.alpha_en = 1;
		bg_alpha_ctrl.bits.alpha_mode = 1;
		bg_alpha_ctrl.bits.alpha_pre_mul = premulti_en;
	} else {
		bg_alpha_ctrl.bits.alpha_en = 0;
	}

	VOP_MODULE_SET(vop2, vp, bg_mix_ctrl, bg_alpha_ctrl.val);
}

static u32 vop2_layer_cfg_update(struct vop2_layer *layer, u32 old_layer_cfg, u8 win_layer_id)
{
	const struct vop_reg *reg = &layer->regs->layer_sel;
	u32 mask = reg->mask;
	u32 shift = reg->shift;

	return (old_layer_cfg & ~(mask << shift)) | ((win_layer_id & mask) << shift);
}

static u16 vop2_calc_bg_ovl_and_port_mux(struct vop2_video_port *vp)
{
	struct vop2_video_port *prev_vp;
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	u16 port_mux_cfg = 0;
	u8 port_mux;
	u8 used_layers = 0;
	int i;

	for (i = 0; i < vop2_data->nr_vps - 1; i++) {
		prev_vp = &vop2->vps[i];
		used_layers += hweight32(prev_vp->win_mask);
		if (vop2->version == VOP_VERSION_RK3588) {
			if (vop2->vps[0].hdr10_at_splice_mode && i == 0)
				used_layers += 1;
			if (vop2->vps[0].hdr10_at_splice_mode && i == 1)
				used_layers -= 1;
			/*
			 * At RK3588 dovi mode, layer1 always used by enhance layer,
			 * so the used_layers at least 3 layers, include:
			 * base layer[video], enhance layer[reserved] and UI layer.
			 */
			if (vop2_is_dovi_mode(prev_vp) && used_layers < 3)
				used_layers++;
		}
		/*
		 * when a window move from vp0 to vp1, or vp0 to vp2,
		 * it should flow these steps:
		 * (1) first commit, disable this windows on VP0,
		 *     keep the win_mask of VP0.
		 * (2) second commit, set this window to VP1, clear
		 *     the corresponding win_mask on VP0, and set the
		 *     corresponding win_mask on VP1.
		 *  This means we only know the decrease of the windows
		 *  number of VP0 until VP1 take it, so the port_mux of
		 *  VP0 should change at VP1's commit.
		 */
		if (used_layers == 0)
			port_mux = 8;
		else
			port_mux = used_layers - 1;

		port_mux_cfg |= port_mux << (prev_vp->id * 4);

		if (port_mux > vop2_data->nr_mixers)
			prev_vp->bg_ovl_dly = 0;
		else
			prev_vp->bg_ovl_dly = (vop2_data->nr_mixers - port_mux) << 1;
	}

	port_mux_cfg |= 7 << (4 * (vop2->data->nr_vps - 1));

	return port_mux_cfg;
}

static void vop2_setup_port_mux(struct vop2_video_port *vp)
{
	struct vop2 *vop2 = vp->vop2;
	u16 port_mux_cfg;

	port_mux_cfg = vop2_calc_bg_ovl_and_port_mux(vp);
	spin_lock(&vop2->reg_lock);
	if (vop2->port_mux_cfg != port_mux_cfg) {
		VOP_CTRL_SET(vop2, ovl_port_mux_cfg, port_mux_cfg);
		vp->skip_vsync = true;
		vop2_cfg_done(&vp->rockchip_crtc.crtc);
		vop2->port_mux_cfg = port_mux_cfg;
		vop2_wait_for_port_mux_done(vop2);
	}
	spin_unlock(&vop2->reg_lock);
}

static void vop2_setup_layer_mixer_for_vp(struct vop2_video_port *vp,
					  const struct vop2_zpos *vop2_zpos)
{
	struct vop2_video_port *prev_vp;
	struct vop2 *vop2 = vp->vop2;
	struct vop2_layer *layer = &vop2->layers[0];
	u8 port_id = vp->id;
	const struct vop2_zpos *zpos;
	struct vop2_win *win;
	u8 used_layers = 0;
	u8 layer_id, win_phys_id;
	u32 layer_cfg_reg_offset = layer->regs->layer_sel.offset;
	u8 nr_layers = vp->nr_layers;
	u32 old_layer_cfg = 0;
	u32 new_layer_cfg = 0;
	u32 atv_layer_cfg;
	int i;

	/*
	 * Win and layer must map one by one, if a win is selected
	 * by two layers, unexpected error may happen.
	 * So when we attach a new win to a layer, we also move the
	 * old win of the layer to the layer where the new win comes from.
	 *
	 */
	for (i = 0; i < port_id; i++) {
		prev_vp = &vop2->vps[i];
		used_layers += hweight32(prev_vp->win_mask);
	}

	old_layer_cfg = vop2->regsbak[layer_cfg_reg_offset >> 2];
	new_layer_cfg = old_layer_cfg;

	if (vp->hdr10_at_splice_mode)
		nr_layers *= 2;

	for (i = 0; i < nr_layers; i++) {
		layer = &vop2->layers[used_layers + i];
		zpos = &vop2_zpos[i];
		win = vop2_find_win_by_phys_id(vop2, zpos->win_phys_id);
		layer_id = win->layer_id;
		win_phys_id = layer->win_phys_id;
		VOP_CTRL_SET(vop2, win_vp_id[win->phys_id], port_id);
		new_layer_cfg = vop2_layer_cfg_update(layer, new_layer_cfg, win->layer_sel_id[vp->id]);
		win->layer_id = layer->id;
		layer->win_phys_id = win->phys_id;
		layer = &vop2->layers[layer_id];
		win = vop2_find_win_by_phys_id(vop2, win_phys_id);
		new_layer_cfg = vop2_layer_cfg_update(layer, new_layer_cfg, win->layer_sel_id[vp->id]);
		win->layer_id = layer_id;
		layer->win_phys_id = win_phys_id;
	}

	atv_layer_cfg = vop2_read_layer_cfg(vop2);
	if (new_layer_cfg != old_layer_cfg &&
	    atv_layer_cfg != old_layer_cfg &&
	    !vp->splice_mode_right) {
		dev_dbg(vop2->dev, "wait old_layer_sel: 0x%x\n", old_layer_cfg);
		vop2_wait_for_layer_cfg_done(vop2, old_layer_cfg);
	}
	vop2_writel(vop2, RK3568_OVL_LAYER_SEL, new_layer_cfg);
	if (new_layer_cfg != old_layer_cfg)
		VOP_CTRL_SET(vop2, ovl_cfg_done_port, vp->id);
	VOP_CTRL_SET(vop2, ovl_port_mux_cfg_done_imd, 0);
}

static void rk3576_extra_layer_sel_for_vp(struct vop2_video_port *vp,
					  const struct vop2_zpos *vop2_zpos)
{
	struct vop2 *vop2 = vp->vop2;
	struct vop2_video_port *vp1 = &vop2->vps[1];
	const struct vop2_zpos *zpos;
	struct vop2_win *win;
	u32 layer_sel = 0;
	u8 layer_sel_id, vp0_nr_layers;
	u8 layer_sel_none = 0xff;
	int i = 0;

	vp->has_extra_layer = false;
	for (i = 0; i < vp->nr_layers; i++) {
		zpos = &vop2_zpos[i];
		win = vop2_find_win_by_phys_id(vop2, zpos->win_phys_id);

		if (is_extra_layer(vop2, win)) {
			vp->has_extra_layer = true;
			break;
		}
	}

	if (vp->has_extra_layer == false)
		return;
	vp0_nr_layers = i;

	for (i = 0; i < vop2->data->nr_layers; i++) {
		layer_sel_id = layer_sel_none;
		if (i < vp->nr_layers - vp0_nr_layers) {
			zpos = &vop2_zpos[vp0_nr_layers + i];
			win = vop2_find_win_by_phys_id(vop2, zpos->win_phys_id);
			if (win->old_vp_mask != win->vp_mask && VOP_WIN_GET(vop2, win, enable))
				DRM_ERROR("must wait %s disabled and change vp_mask[0x%x->0x%x]\n",
					  win->name, win->old_vp_mask, win->vp_mask);
			layer_sel_id = win->layer_sel_id[vp1->id];
		}
		layer_sel |= layer_sel_id << i * 4;
	}
	VOP_MODULE_SET(vop2, vp1, layer_sel, layer_sel);
}

static void vop3_setup_layer_sel_for_vp(struct vop2_video_port *vp,
					const struct vop2_zpos *vop2_zpos)
{
	struct vop2 *vop2 = vp->vop2;
	const struct vop3_ovl_regs *ovl_regs = vop2->data->vp[vp->id].ovl_regs;
	const struct vop2_zpos *zpos;
	struct vop2_win *win;
	u32 layer_sel = 0;
	u8 layer_sel_id;
	u8 layer_sel_none = 0xf;
	int i;
	int nr_layers = vop2->data->nr_layers;

	if (vp->reserved_plane_phy_id != ROCKCHIP_VOP2_PHY_ID_INVALID) {
		/* set reserved layer at the top layer */
		nr_layers -= 1;
		win = vop2_find_win_by_phys_id(vop2, vp->reserved_plane_phy_id);
		layer_sel = win->layer_sel_id[vp->id] << nr_layers * 4;
	}

	for (i = 0; i < nr_layers; i++) {
		layer_sel_id = layer_sel_none;
		if (i < vp->nr_layers) {
			zpos = &vop2_zpos[i];
			win = vop2_find_win_by_phys_id(vop2, zpos->win_phys_id);
			if (win->old_vp_mask != win->vp_mask && VOP_WIN_GET(vop2, win, enable))
				DRM_ERROR("must wait %s disabled and change vp_mask[0x%x->0x%x]\n",
					  win->name, win->old_vp_mask, win->vp_mask);
			layer_sel_id = win->layer_sel_id[vp->id];
		}
		layer_sel |= layer_sel_id << i * 4;
	}
	VOP_MODULE_SET(vop2, vp, layer_sel, layer_sel);

	if (ovl_regs->extra_mix_regs)
		rk3576_extra_layer_sel_for_vp(vp, vop2_zpos);
}

/*
 * HDR window is fixed(not move in the overlay path with port_mux change)
 * and is the most slow window. And the bg is the fast. So other windows
 * and bg need to add delay number to keep align with the most slow window.
 * The delay number list in the trm is a relative value for port_mux set at
 * last level.
 */
static void vop2_setup_dly_for_vp(struct vop2_video_port *vp)
{
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	struct vop2_video_port *left_vp = vp->left_vp;
	struct drm_crtc *crtc = &vp->rockchip_crtc.crtc;
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct drm_display_mode *adjusted_mode = &crtc->state->adjusted_mode;
	u32 bg_dly = vp_data->pre_scan_max_dly[0];
	u16 hsync_len;
	u16 hdisplay;
	u32 pre_scan_dly;

	if (vp_data->hdr_table)  {
		if (vp->hdr_in) {
			if (vp->hdr_out)
				bg_dly = vp_data->pre_scan_max_dly[2];
		} else {
			if (vp->hdr_out)
				bg_dly = vp_data->pre_scan_max_dly[1];
			else
				bg_dly = vp_data->pre_scan_max_dly[3];
		}
	}

	if (!vp->hdr_in ||
	    (vop2->version == VOP_VERSION_RK3588 && vp->hdr_out))
		bg_dly -= vp->bg_ovl_dly;

	/*
	 * right vp share the same crtc state in splice mode
	 */
	if (vp->splice_mode_right) {
		vcstate = to_rockchip_crtc_state(left_vp->rockchip_crtc.crtc.state);
		adjusted_mode = &left_vp->rockchip_crtc.crtc.state->adjusted_mode;
	}
	hsync_len = adjusted_mode->crtc_hsync_end - adjusted_mode->crtc_hsync_start;
	hdisplay = adjusted_mode->crtc_hdisplay;

	/*
	 * splice mode: hdisplay must roundup as 4 pixel,
	 * no splice mode: hdisplay must roundup as 2 pixel.
	 */
	if (vcstate->splice_mode)
		pre_scan_dly = bg_dly + (roundup(hdisplay, 4) >> 2) - 1;
	else
		pre_scan_dly = bg_dly + (roundup(hdisplay, 2) >> 1) - 1;

	if (vop2->version == VOP_VERSION_RK3588 && hsync_len < 8)
		hsync_len = 8;

	pre_scan_dly = (pre_scan_dly << 16) | hsync_len;

	VOP_MODULE_SET(vop2, vp, bg_dly, bg_dly);
	/* Disable bg bottom overlay */
	if (vop2_is_dovi_mode(vp)) {
		VOP_MODULE_SET(vop2, vp, dp_line_end_mode, 1);
		VOP_MODULE_SET(vop2, vp, dp_bg_bottom_disable, 1);
	}
	/* will be rewrite at dovi_mode_config when at dovi mode */
	VOP_MODULE_SET(vop2, vp, pre_scan_htiming, pre_scan_dly);
}

static void vop2_setup_dly_for_window(struct vop2_video_port *vp, const struct vop2_zpos *vop2_zpos)
{
	struct vop2 *vop2 = vp->vop2;
	struct vop2_plane_state *vpstate;
	const struct vop2_zpos *zpos;
	struct drm_plane *plane;
	struct vop2_win *win;
	uint32_t dly;
	int i = 0;

	for (i = 0; i < vp->nr_layers; i++) {
		zpos = &vop2_zpos[i];
		win = vop2_find_win_by_phys_id(vop2, zpos->win_phys_id);
		/*
		 * right vp share the same plane state in splice mode
		 */
		if (vp->splice_mode_right) {
			plane = &win->left_win->base;
			vpstate = to_vop2_plane_state(plane->state);
		} else {
			plane = &win->base;
			vpstate = to_vop2_plane_state(plane->state);
		}

		if (vp->hdr_in && !vp->hdr_out && !vpstate->hdr_in) {
			dly = win->dly[VOP2_DLY_MODE_HISO_S];
			dly += vp->bg_ovl_dly;
		} else if (vp->hdr_in && vp->hdr_out && vpstate->hdr_in) {
			dly = win->dly[VOP2_DLY_MODE_HIHO_H];
			dly -= vp->bg_ovl_dly;
		} else if (vop2_is_dovi_mode(vp)) {
			if (vp->dovi_hdr_in) {
				if (vpstate->dovi_input_type)
					dly = win->dly[VOP2_DLY_MODE_DOVI_IN_CORE1];
				else
					dly = win->dly[VOP2_DLY_MODE_DOVI_IN_CORE2];
			} else {
				if (vpstate->dovi_input_type)
					dly = win->dly[VOP2_DLY_MODE_NONDOVI_IN_CORE1];
				else
					dly = win->dly[VOP2_DLY_MODE_NONDOVI_IN_CORE2];
			}
		} else {
			dly = win->dly[VOP2_DLY_MODE_DEFAULT];
		}
		if (vop2_cluster_window(win))
			dly |= dly << 8;

		VOP_CTRL_SET(vop2, win_dly[win->phys_id], dly);
	}
}

static void rk3588_vop2_setup_hdr10_splice_layer_mixer(struct drm_crtc *crtc,
						       struct vop2_zpos *vop2_zpos,
						       struct vop2_zpos *vop2_zpos_splice)
{
	int zpos_id, i;
	struct vop2_zpos *vop2_zpos_splice_hdr;
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;

	vop2_zpos_splice_hdr = kmalloc_array(vop2->data->win_size, sizeof(*vop2_zpos),
					 GFP_KERNEL);
	if (!vop2_zpos_splice_hdr)
		goto out;

	zpos_id = 0;
	vop2_zpos_splice_hdr[zpos_id].zpos = zpos_id;
	vop2_zpos_splice_hdr[zpos_id].win_phys_id = vop2_zpos[0].win_phys_id;
	vop2_zpos_splice_hdr[zpos_id].plane = vop2_zpos[0].plane;

	zpos_id++;
	vop2_zpos_splice_hdr[zpos_id].zpos = zpos_id;
	vop2_zpos_splice_hdr[zpos_id].win_phys_id = vop2_zpos_splice[0].win_phys_id;
	vop2_zpos_splice_hdr[zpos_id].plane = vop2_zpos_splice[0].plane;

	for (i = 1; i < vp->nr_layers; i++) {
		zpos_id++;
		vop2_zpos_splice_hdr[zpos_id].zpos = zpos_id;
		vop2_zpos_splice_hdr[zpos_id].win_phys_id = vop2_zpos[i].win_phys_id;
		vop2_zpos_splice_hdr[zpos_id].plane = vop2_zpos[i].plane;
	}

	for (i = 1; i < vp->nr_layers; i++) {
		zpos_id++;
		vop2_zpos_splice_hdr[zpos_id].zpos = zpos_id;
		vop2_zpos_splice_hdr[zpos_id].win_phys_id = vop2_zpos_splice[i].win_phys_id;
		vop2_zpos_splice_hdr[zpos_id].plane = vop2_zpos_splice[i].plane;
	}
	vop2_setup_layer_mixer_for_vp(vp, vop2_zpos_splice_hdr);

out:
	kfree(vop2_zpos_splice_hdr);
}

static struct clk *vop2_get_switch_dclk(struct vop2_video_port *vp)
{
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	struct vop2_video_port *dclk_switch_vp;
	uint32_t dclk_switch_id;

	if (!vp_data->dclk_switch_id)
		return NULL;

	dclk_switch_id = ffs(vp_data->dclk_switch_id) - 1;
	if (dclk_switch_id >= vop2_data->nr_vps || dclk_switch_id >= ARRAY_SIZE(vop2->vps))
		return NULL;
	dclk_switch_vp = &vop2->vps[dclk_switch_id];

	return dclk_switch_vp->dclk;
}

static void vop2_crtc_dclk_seamless_switch(struct drm_crtc *crtc)
{
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct drm_display_mode *adjust_mode = &crtc->state->adjusted_mode;
	struct vop2_clk *dclk;
	char clk_name[32];
	unsigned int dclk_src;
	unsigned int vrefresh;
	u64 dclk_rate;
	int ret;

	DRM_DEV_INFO(vop2->dev, "change refresh rate by changing dclk\n");

	if (!vp->dclk_switch) {
		vp->dclk_switch = vop2_get_switch_dclk(vp);
		if (!vp->dclk_switch)
			return;
	}

	dclk_src = VOP_MODULE_GET(vop2, vp, dclk_src_sel);

	snprintf(clk_name, sizeof(clk_name), "dclk%d", vp->id);
	dclk = vop2_clk_get(vop2, clk_name);
	if (!dclk) {
		DRM_DEV_INFO(vop2->dev, "can't find dclk%d\n", vp->id);
		return;
	}

	vrefresh = drm_mode_vrefresh(adjust_mode);
	DRM_DEV_INFO(vop2->dev, "origin fresh rate:%u, request fresh rate:%u\n",
		     vrefresh, vcstate->request_refresh_rate);

	if (vp->loader_protect && !dclk->rate)
		dclk->rate = clk_get_rate(vp->dclk);

	if (!vp->dclk_switch_enabled) {
		vp->dclk_switch_enabled = true;
		ret = clk_prepare_enable(vp->dclk_switch);
		if (ret < 0)
			DRM_DEV_ERROR(vop2->dev, "failed to enable dclk switch %d\n", ret);
	}

	dclk_rate = (unsigned long long)dclk->rate * vcstate->request_refresh_rate;
	do_div(dclk_rate, vrefresh);

	DRM_DEV_INFO(vop2->dev, "origin dclk rate:%lu, request dclk rate:%llu\n",
		     dclk->rate, dclk_rate);
	if (dclk_rate > (VOP2_MAX_DCLK_RATE * 1000))
		return;

	if (dclk_src) {
		rockchip_drm_dclk_set_rate(vop2->version, vp->dclk, dclk_rate);
		DRM_DEV_INFO(vop2->dev, "set %s to %llu, get %lu\n",
			     __clk_get_name(vp->dclk), dclk_rate, clk_get_rate(vp->dclk));
	} else {
		rockchip_drm_dclk_set_rate(vop2->version, vp->dclk_switch, dclk_rate);
		DRM_DEV_INFO(vop2->dev, "set %s to %llu, get %lu\n",
			     __clk_get_name(vp->dclk_switch), dclk_rate,
			     clk_get_rate(vp->dclk_switch));
	}

	VOP_MODULE_SET(vop2, vp, dclk_src_sel, dclk_src ? 0 : 1);
}

static void vop2_crtc_hfp_seamless_switch(struct drm_crtc *crtc)
{
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct drm_display_mode *adjust_mode = &crtc->state->adjusted_mode;
	u32 hsync_len;
	unsigned int vrefresh;
	unsigned int new_htotal, hfp, new_hfp;

	DRM_DEV_INFO(vop2->dev, "change refresh rate by changing hfp\n");
	vrefresh = drm_mode_vrefresh(adjust_mode);

	/* calculate new hfp for new refresh rate */
	new_htotal = adjust_mode->htotal * vrefresh / vcstate->request_refresh_rate;
	hfp = adjust_mode->hsync_start -  adjust_mode->hdisplay;
	new_hfp = hfp + new_htotal - adjust_mode->htotal;

	DRM_DEV_INFO(vop2->dev, "origin fresh rate:%u, request fresh rate:%u\n",
		     vrefresh, vcstate->request_refresh_rate);
	DRM_DEV_INFO(vop2->dev, "origin hfp:%u, request hfp:%u\n", hfp, new_hfp);
	/* config vop2 htotal register */
	hsync_len = VOP_MODULE_GET(vop2, vp, htotal_pw) & 0xffff;
	VOP_MODULE_SET(vop2, vp, htotal_pw, (new_htotal << 16) | hsync_len);
}

static void
vop2_crtc_update_vrr_timing(struct drm_crtc *crtc, unsigned int new_vtotal, unsigned int new_vfp)
{
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct drm_display_mode *adjust_mode = &crtc->state->adjusted_mode;

	/* config vop2 vtotal register */
	VOP_MODULE_SET(vop2, vp, dsp_vtotal, new_vtotal);

	/* config dsc vtotal register */
	if (vcstate->dsc_enable) {
		struct vop2_dsc *dsc;

		dsc = &vop2->dscs[vcstate->dsc_id];
		VOP_MODULE_SET(vop2, dsc, dsc_vtotal, new_vtotal);

		if (vcstate->output_flags & ROCKCHIP_OUTPUT_DUAL_CHANNEL_LEFT_RIGHT_MODE) {
			dsc = &vop2->dscs[vcstate->dsc_id ? 0 : 1];
			VOP_MODULE_SET(vop2, dsc, dsc_vtotal, new_vtotal);
		}
	}

	/*
	 * Config all connectors attached to this crtc except HDMI. HDMI does not
	 * require VFP configuration. HDMI_GAMING_VRR calls this function from the
	 * vsync interrupt handler, and the mutex lock rockchip_drm_sub_dev_lock
	 * in rockchip_connector_update_vfp_for_vrr() is not allowed to be used in
	 * an interrupt handler.
	 */
	if (!output_if_is_hdmi(vcstate->output_if))
		rockchip_connector_update_vfp_for_vrr(crtc, adjust_mode, new_vfp);
}

static void vop2_crtc_vfp_seamless_switch(struct drm_crtc *crtc)
{
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct drm_display_mode *adjust_mode = &crtc->state->adjusted_mode;
	struct rockchip_hdmi_vrr_state *hdmi_vrr = &vcstate->hdmi_vrr;
	unsigned int vrefresh = 0, vrefresh_khz = 0;
	unsigned int new_vtotal = 0, vfp = 0, new_vfp = 0, max_vtotal = 0;
	u8 brr_vic;
	u32 current_line = 0;

	DRM_DEV_DEBUG(vop2->dev, "change refresh rate by changing vfp\n");
	/*
	 * If next_tfr_val is no zero, current mode is hdmi qms-vrr.
	 * If next_tfr_val is 0, it indicates that current mode is hdmi
	 * gaming-vrr/fva, or eDP/DSI vrr.
	 */
	if (vcstate->hdmi_vrr.vrr_type == HDMI_QMS_VRR) {
		brr_vic = drm_match_cea_mode(adjust_mode);
		if (!brr_vic) {
			DRM_ERROR("qms vrr can't support resolution:\n");
			DRM_ERROR(DRM_MODE_FMT "\n", DRM_MODE_ARG(adjust_mode));
			return;
		}

		vrefresh_khz = rockchip_hdmi_vrr_tfr_match_to_vrefresh(hdmi_vrr->next_tfr_val);
		if (!vrefresh_khz) {
			DRM_ERROR("qms vrr unsupported tfr:%d\n", hdmi_vrr->next_tfr_val);
			return;
		}

		hdmi_vrr->mconst_val = rockchip_hdmi_vrr_get_vrrconf_mconst(brr_vic, vrefresh_khz);
		if (!hdmi_vrr->mconst_val) {
			DRM_ERROR("qms vrr can't find mconst_val\n");
			return;
		}

		hdmi_vrr->vrr_frame_cnt = 0;
		new_vtotal = rockchip_hdmi_vrr_calc_new_vtotal(hdmi_vrr->mconst_val,
							       hdmi_vrr->vrr_frame_cnt);
		if (!new_vtotal) {
			DRM_ERROR("qms vrr invalid vtotal\n");
			return;
		}
		hdmi_vrr->vrr_frame_cnt++;
		vfp = adjust_mode->vsync_start - adjust_mode->vdisplay;
		new_vfp = vfp + new_vtotal - adjust_mode->vtotal;
		hdmi_vrr->refresh_rate_ready_to_change = false;
	} else if (vcstate->hdmi_vrr.vrr_type == HDMI_GAMING_VRR) {
		vrefresh = drm_mode_vrefresh(adjust_mode);
		if (!vrefresh)
			return;

		new_vtotal = adjust_mode->crtc_vtotal * vrefresh / vcstate->max_refresh_rate;
		max_vtotal = adjust_mode->crtc_vtotal * vrefresh / vcstate->min_refresh_rate;

		/*
		 * Clamp new_vtotal to the lower bound. The vtotal must not be less than
		 * the BRR (Base Refresh Rate) vtotal, which corresponds to the highest
		 * refresh rate (minimum vtotal).
		 */
		if (new_vtotal < adjust_mode->crtc_vtotal)
			new_vtotal = adjust_mode->crtc_vtotal;

		/* Get the current number of lines scanned by VOP  */
		current_line = vop2_read_vcnt(vp);

		/*
		 * If the current VOP scan line is too close to the max vtotal, because vtotal
		 * register value has already been set to max vtotal in the interrupt
		 * handler when the previous vsync interrupt was triggered, and a new
		 * vsync interrupt is about to occur. At this point, setting the vtotal
		 * register close to max vtotal is of little significance.
		 */
		if (current_line + VOP2_VFP_EXTEND_MARGIN > max_vtotal)
			return;

		/*
		 * If the current VOP scan line is too close to the new vtotal (within
		 * VOP2_VFP_SAFE_MARGIN lines), the frame timing would be violated.
		 * Extend the vtotal by VOP2_VFP_EXTEND_MARGIN lines beyond the current
		 * scan position to keep the VOP from overtaking the vertical total.
		 */
		if (current_line + VOP2_VFP_SAFE_MARGIN >= new_vtotal)
			new_vtotal = current_line + VOP2_VFP_EXTEND_MARGIN;

		vfp = adjust_mode->crtc_vsync_start - adjust_mode->crtc_vdisplay;
		new_vfp = vfp + new_vtotal - adjust_mode->crtc_vtotal;
	} else {
		vrefresh = drm_mode_vrefresh(adjust_mode);

		/* calculate new vfp for new refresh rate */
		new_vtotal = adjust_mode->crtc_vtotal * vrefresh / vcstate->request_refresh_rate;
		vfp = adjust_mode->crtc_vsync_start - adjust_mode->crtc_vdisplay;
		new_vfp = vfp + new_vtotal - adjust_mode->crtc_vtotal;
	}

	vop2_crtc_update_vrr_timing(crtc, new_vtotal, new_vfp);
}

static void vop2_crtc_update_vrr(struct drm_crtc *crtc)
{
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct drm_crtc_state *cstate = vp->rockchip_crtc.crtc.state;
	unsigned long flags;
	bool set_vrr_enable = false;
	bool timing_switch = false;

	spin_lock_irqsave(&vop2->irq_lock, flags);

	if (output_if_is_hdmi(vcstate->output_if)) {
		/*
		 * Enabling Gaming VRR: first commit after vrr_enabled
		 * instructs HDMI to start sending EMP packets. VOP timing
		 * switch happens after the gap expires in the vsync irq.
		 */
		if (vcstate->hdmi_vrr.vrr_type == HDMI_GAMING_VRR &&
		    vcstate->hdmi_vrr.emp_frame_gap) {
			set_vrr_enable = true;
		} else if (vcstate->hdmi_vrr.vrr_type == HDMI_VRR_OFF &&
			   vcstate->hdmi_vrr.emp_frame_gap == 0) {
			/*
			 * Disabling Gaming VRR: after the vsync irq has restored the base
			 * refresh rate timing and the gap has expired, tell HDMI to
			 * stop sending EMP packets. Set emp_frame_gap to a sentinel
			 * value (GAP + 1) to prevent re-triggering.
			 * FIXME: When emp_frame_gap reaches zero during VRR disable, HDMI EMP
			 * stop depends on the next atomic_flush. If userspace submits no new
			 * frames (fully static), EMP packets continue indefinitely, leaving
			 * the TV in VRR mode. This is harmless for static content but needs
			 * further investigation with more VRR TV models.
			 */
			vcstate->hdmi_vrr.emp_frame_gap = VOP2_HDMI_EMP_FRAME_GAP + 1;
			set_vrr_enable = true;
		} else if (vcstate->hdmi_vrr.refresh_rate_ready_to_change) {
			timing_switch = true;
		}
	} else if (vp->refresh_rate_change) {
		timing_switch = true;
	}

	spin_unlock_irqrestore(&vop2->irq_lock, flags);

	if (set_vrr_enable)
		rockchip_connector_vrr_enable(crtc, cstate);

	if (!timing_switch)
		return;

	if (!vcstate->min_refresh_rate || !vcstate->max_refresh_rate)
		return;

	/*
	 * In Gaming VRR, the refresh rate is dynamically derived from the rate
	 * at which userspace submits new frames so it does not rely on the
	 * request_refresh_rate configured via the DRM "variable refresh rate"
	 * property to specify the refresh rate.
	 */
	if (vcstate->hdmi_vrr.vrr_type != HDMI_GAMING_VRR) {
		if (vcstate->request_refresh_rate < vcstate->min_refresh_rate ||
		    vcstate->request_refresh_rate > vcstate->max_refresh_rate) {
			DRM_ERROR("invalid rate:%d\n", vcstate->request_refresh_rate);
			return;
		}
	}

	switch (vcstate->vrr_mode) {
	case ROCKCHIP_VRR_DCLK_MODE:
		vop2_crtc_dclk_seamless_switch(crtc);
		break;
	case ROCKCHIP_VRR_HFP_MODE:
		vop2_crtc_hfp_seamless_switch(crtc);
		break;
	case ROCKCHIP_VRR_VFP_MODE:
		vop2_crtc_vfp_seamless_switch(crtc);
		fallthrough;
	default:
		break;
	}
}

static bool post_sharp_enabled(struct drm_crtc *crtc)
{
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];

	if (!(vp_data->feature & VOP_FEATURE_POST_SHARP))
		return false;

	if (!vcstate->post_sharp_data || !vcstate->post_sharp_data->data)
		return false;

	if (vcstate->left_margin != 100 || vcstate->right_margin != 100 ||
	    vcstate->top_margin != 100 || vcstate->bottom_margin != 100) {
		DRM_DEV_ERROR(vop2->dev, "post scale is enabled, sharp can't be enabled\n");
		return false;
	}

	return true;
}

static void vop2_crtc_update_zpos_for_dovi(struct drm_crtc *crtc, struct vop2_zpos *vop2_zpos)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	struct drm_plane *plane;
	struct vop2_plane_state *vpstate;
	bool has_base_layer = false;
	uint8_t nr_layers = 0;

	drm_atomic_crtc_for_each_plane(plane, crtc) {
		vpstate = to_vop2_plane_state(plane->state);
		if (vpstate->dovi_input_type == DOVI_BASE_LAYER) {
			has_base_layer = true;
			vpstate->hdr_type = HDR_DOVI;
		}
	}

	/*
	 * At RK3588 force DOVI mode[only have UI->coer2 and none base layer to core1]
	 * the UI layer must from layer2 and connect to core2, so insert unused win to
	 * layer0.
	 */
	if (vp->nr_layers == 1 && has_base_layer == false) {
		struct vop2_zpos vop2_zpos0;
		int phys_id, freed_phy_id = ROCKCHIP_VOP2_PHY_ID_INVALID;
		int zpos0_phy_id = vop2_zpos[0].win_phys_id;
		unsigned long win_mask = vp->win_mask;

		/* find freed layer to core1 */
		for_each_set_bit(phys_id, &win_mask, ROCKCHIP_MAX_LAYER) {
			if (phys_id != zpos0_phy_id &&
			    phys_id != vop2_data->dovi->enhance_layer_phy_id) {
				freed_phy_id = phys_id;
				break;
			}
		}
		if (freed_phy_id == ROCKCHIP_VOP2_PHY_ID_INVALID) {
			DRM_DEV_ERROR(vop2->dev, "Can't find freed phy id for dovi core1\n");
			return;
		}

		memcpy(&vop2_zpos0, &vop2_zpos[0], sizeof(struct vop2_zpos));
		vp->nr_layers++;
		vop2_zpos[0].zpos = 0;
		vop2_zpos[0].win_phys_id = freed_phy_id;

		memcpy(&vop2_zpos[1], &vop2_zpos0, sizeof(struct vop2_zpos));
		vop2_zpos[1].zpos = 1;
	}
	nr_layers = vp->nr_layers;

	/*
	 * At RK3588 dovi mode, the layer0 and layer1 is used for dovi layer,
	 * layer0 for base layer, layer1 for enhance layer, the enhance layer
	 * is option, but it's always occupy this layer, and the other layer
	 * must be assigned from layer2, so copy the other layers to &vop_zpos[2].
	 */
	if (vp->nr_layers > 1) {
		struct vop2_zpos *vop2_zpos_tmp;
		int i = 0;

		vop2_zpos_tmp = kmalloc_array(nr_layers - 1, sizeof(struct vop2_zpos), GFP_KERNEL);
		if (!vop2_zpos_tmp)
			return;

		/* Insert esmart3 as core1 enhance layer to zpos1 */
		memcpy(vop2_zpos_tmp, &vop2_zpos[1], (nr_layers - 1) * sizeof(struct vop2_zpos));
		vp->nr_layers++;
		vop2_zpos[1].zpos = 1;
		vop2_zpos[1].win_phys_id = vop2_data->dovi->enhance_layer_phy_id;
		memcpy(&vop2_zpos[2], vop2_zpos_tmp, (nr_layers - 1) * sizeof(struct vop2_zpos));
		for (i = 0; i < nr_layers - 1; i++)
			vop2_zpos[2 + i].zpos = 2 + i;

		kfree(vop2_zpos_tmp);
	}
}

static void vop3_cgc_s2h_data_config(struct vop2_video_port *vp, struct cgc_s2h_data *cgc_s2h_data,
				     dma_addr_t *tone_lut_mst, u32 ctrl_offset, u32 invgamma_offset)
{
	struct vop2 *vop2 = vp->vop2;
	struct rockchip_gem_object *lut_gem_obj;
	int i;
	uint32_t *tone_lut_kvaddr;
	uint32_t *coe_data;

	if (!vp->hdr_lut_gem_obj) {
		lut_gem_obj = rockchip_gem_create_object(vop2->drm_dev,
							 RK_HDR_CGC_AXI_TAB_LENGTH * 4, true, 0);
		if (IS_ERR(lut_gem_obj)) {
			DRM_ERROR("create hdr lut obj failed\n");
			return;
		}
		vp->hdr_lut_gem_obj = lut_gem_obj;
	}

	*tone_lut_mst = vp->hdr_lut_gem_obj->dma_addr;

	tone_lut_kvaddr = (u32 *)vp->hdr_lut_gem_obj->kvaddr;

	if (ctrl_offset == RK3528_SDR2HDR_CTRL)
		/* s2h axi offset is 0x408 */
		tone_lut_kvaddr += (RK_HDRVIVID_TONE_SCA_TAB_LENGTH + 1);
	else
		/* cgc axi offset is 0x5e0 */
		tone_lut_kvaddr += (RK_HDRVIVID_TONE_SCA_TAB_LENGTH + CGC_S2H_OETF_LENGTH + 2);

	for (i = 0; i < CGC_S2H_OETF_LENGTH; i++)
		*tone_lut_kvaddr++ = cgc_s2h_data->cgc_s2h_oetf[i];

	vop2_writel(vop2, ctrl_offset, cgc_s2h_data->cgc_s2h_ctrl);

	coe_data = &cgc_s2h_data->cgc_s2h_coe0;

	/* coe regs config */
	for (i = 0; i < CGC_S2H_COE_LENGTH; i++)
		vop2_writel(vop2, ctrl_offset + 4 * (i + 1), *coe_data++);

	for (i = 0; i < INV_GAMMA_DIFF_SHIFT_LENGTH; i++)
		vop2_writel(vop2, invgamma_offset + i * 4,
			    cgc_s2h_data->cgc_s2h_inv_gamma_diff_shift[i]);

	for (i = 0; i < INV_GAMMA_START_IDX_LENGTH; i++)
		vop2_writel(vop2, invgamma_offset + 0x120 + i * 4,
			    cgc_s2h_data->cgc_s2h_inv_gamma_start_idx[i]);

	for (i = 0; i < INV_GAMMA_CHANGE_IDX_LENGTH; i++)
		vop2_writel(vop2, invgamma_offset + 0x140 + i * 4,
			    cgc_s2h_data->cgc_s2h_inv_gamma_change_idx[i]);
}

static void vop3_setup_vp_cgc_s2h(struct vop2_video_port *vp)
{
	struct vop2 *vop2 = vp->vop2;
	struct drm_crtc_state *cstate = vp->rockchip_crtc.crtc.state;
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(cstate);
	struct hdr_extend *hdr_extend = NULL;
	struct cgc_s2h_data *s2h_data = NULL;
	dma_addr_t tone_lut_mst = 0;

	VOP_MODULE_SET(vop2, vp, sdr2hdr_en, 0);
	VOP_MODULE_SET(vop2, vp, sdr2hdr_path_en, 0);
	VOP_MODULE_SET(vop2, vp, sdr2hdr_auto_gating_en, 1);

	if (vcstate && vcstate->hdr_ext_data)
		hdr_extend = (struct hdr_extend *)vcstate->hdr_ext_data->data;

	if (!hdr_extend || vp->bypass_mode)
		return;

	if (!(hdr_extend->hdr_type & RK_HDR_CGC_S2H_MASK)) {
		DRM_ERROR("invalid cgc s2h type\n");
		return;
	}

	s2h_data = &hdr_extend->cgc_s2h_data;

	if (s2h_data->cgc_mode < HDR102SDR || s2h_data->cgc_mode > CGC) {
		DRM_ERROR("Invalid HDR mode:%d, beyond the mode range\n", s2h_data->cgc_mode);
		return;
	}

	vop3_cgc_s2h_data_config(vp, s2h_data, &tone_lut_mst, RK3528_SDR2HDR_CTRL,
				 RK3528_SDRINVGAMMA_CURVE);

	vp->sdr2hdr_en = true;
	/* s2h needs to operate in the rgb domain */
	vcstate->yuv_overlay = false;

	VOP_MODULE_SET(vop2, vp, sdr2hdr_en, 1);
	VOP_MODULE_SET(vop2, vp, sdr2hdr_path_en, 1);
	VOP_MODULE_SET(vop2, vp, sdr2hdr_auto_gating_en, 0);
	VOP_MODULE_SET(vop2, vp, lut_dma_rid, vp->lut_dma_rid - vp->id);
	VOP_MODULE_SET(vop2, vp, hdr_lut_mode, 1);
	VOP_MODULE_SET64(vop2, vp, hdr_lut_mst, tone_lut_mst);
	VOP_MODULE_SET(vop2, vp, hdr_lut_update_en, 1);
	VOP_CTRL_SET(vop2, lut_dma_en, 1);
}

static void vop3_setup_cgc(struct vop2_video_port *vp, struct vop2_win *win,
			   struct cgc_s2h_data *cgc_data, u8 layer)
{
	struct vop2 *vop2 = vp->vop2;
	struct drm_plane *plane = &win->base;
	struct vop2_plane_state *vpstate = to_vop2_plane_state(plane->state);
	struct drm_crtc_state *cstate = vp->rockchip_crtc.crtc.state;
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(cstate);
	dma_addr_t lut_mst = 0;

	vop3_cgc_s2h_data_config(vp, cgc_data, &lut_mst, RK3572_CGC_CTRL,
				 RK3572_CGCINVGAMMA_CURVE);

	VOP_MODULE_SET(vop2, vp, cgc_path_en, 1);
	VOP_MODULE_SET(vop2, vp, cgc_layer_sel, layer);
	VOP_MODULE_SET(vop2, vp, lut_dma_rid, vp->lut_dma_rid - vp->id);
	VOP_MODULE_SET(vop2, vp, hdr_lut_mode, 1);
	VOP_MODULE_SET64(vop2, vp, hdr_lut_mst, lut_mst);
	VOP_MODULE_SET(vop2, vp, hdr_lut_update_en, 1);
	VOP_CTRL_SET(vop2, lut_dma_en, 1);

	vpstate->cgc_en = true;
	vp->cgc_en = true;
	/* cgc needs to operate in the rgb domain */
	vcstate->yuv_overlay = false;
}

static void vop3_setup_plane_ext_data(struct vop2_video_port *vp,
				      const struct vop2_zpos *vop2_zpos)
{
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_video_port_data *vp_data = &vop2->data->vp[vp->id];
	const struct vop2_zpos *zpos;
	struct drm_plane *plane;
	struct drm_plane_state *pstate;
	struct vop2_plane_state *vpstate;
	struct vop2_win *win;
	struct cgc_s2h_data *cgc_data = NULL;
	struct rk_plane_extend_data *extend_data = NULL;
	u32 i;

	VOP_MODULE_SET(vop2, vp, cgc_path_en, 0);
	VOP_MODULE_SET(vop2, vp, hdr10_en, 0);
	VOP_MODULE_SET(vop2, vp, hdrvivid_en, 0);
	VOP_MODULE_SET(vop2, vp, hdrvivid_bypass_en, 0);
	if (!vp->sdr2hdr_en)
		VOP_MODULE_SET(vop2, vp, hdr_lut_update_en, 0);
	VOP_CTRL_SET(vop2, metadata_lut_en, 0);

	for (i = 0; i < vp->nr_layers; i++) {
		zpos = &vop2_zpos[i];
		win = vop2_find_win_by_phys_id(vop2, zpos->win_phys_id);

		plane = &win->base;
		pstate = plane->state;
		vpstate = to_vop2_plane_state(plane->state);
		vpstate->hdr_in = false;
		vpstate->hdr2sdr_en = false;
		vpstate->cgc_en = false;
		extend_data = NULL;

		/* skip inactive plane */
		if (!vop2_plane_active(pstate))
			continue;

		if (vpstate->ext_data)
			extend_data = (struct rk_plane_extend_data *)vpstate->ext_data->data;

		if (!extend_data || vp->bypass_mode)
			continue;

		if (extend_data->type == RK_PLANE_EXTEND_DATA_CGC) {
			if (i >= vp_data->hdr_cgc_layer_num) {
				DRM_ERROR("plane cgc layer is %d, out of range\n", i);
			} else {
				cgc_data = &extend_data->cgc_s2h_data;
				/* plane cgc config, use for colorspace convert */
				vop3_setup_cgc(vp, win, cgc_data, i);
			}
		} else if (extend_data->type == RK_PLANE_EXTEND_DATA_HDR) {
			if (i >= vp_data->hdr_cgc_layer_num)
				DRM_ERROR("plane hdr layer is %d, out of range\n", i);
			else
				/* plane hdr/hdr2sdr config */
				vop3_setup_hdr_data(vp, zpos->win_phys_id, i);
		}
	}
}

static void vop2_crtc_atomic_begin(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_video_port_data *vp_data = &vop2->data->vp[vp->id];
	struct vop2_video_port *splice_vp = &vop2->vps[vp_data->splice_vp_id];
	struct drm_plane *plane;
	struct vop2_plane_state *vpstate;
	struct vop2_zpos *vop2_zpos;
	struct vop2_zpos *vop2_zpos_splice = NULL;
	struct vop2_cluster cluster;
	uint8_t nr_layers = 0;
	uint8_t splice_nr_layers = 0;
	bool hdr10_in = false;
	bool hdr10_at_splice_mode = false;
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);

	/* sharp must work in yuv color space */
	if (post_sharp_enabled(crtc))
		vcstate->yuv_overlay = true;
	else
		vcstate->yuv_overlay = is_yuv_output(vcstate->bus_format);
	vop2_zpos = kmalloc_array(vop2->data->win_size, sizeof(*vop2_zpos), GFP_KERNEL);
	if (!vop2_zpos)
		return;
	if (vcstate->splice_mode) {
		vop2_zpos_splice = kmalloc_array(vop2->data->win_size, sizeof(*vop2_zpos),
						 GFP_KERNEL);
		if (!vop2_zpos_splice)
			goto out;
	}

	/*
	 * Avoid commit new plane time close to vsync at async mode, the
	 * following case maybe lead to error:
	 * vsync[1] -> update plane[2] -> config done[3] -> update plane[4] -> vsync[5]
	 * If new vsync[5] insert step 4, only part of plane register complete,
	 * this will lead to part of plane register take effect and lead to error.
	 *
	 * So we introduce this safeguard, when commit time exceeds 15/16 of a frame,
	 * this commit will be postponed to the next frame.
	 */
	if (state->legacy_cursor_update) {
		u16 vtotal = VOP_MODULE_GET(vop2, vp, dsp_vtotal);
		u32 assigned_line = vtotal * 15 >> 4;
		u32 current_line = vop2_read_vcnt(vp);

		if (current_line > assigned_line)
			vop2_wait_for_scan_timing_max_to_assigned_line(vp, current_line, assigned_line);
	}

	/* Process cluster sub windows overlay. */
	drm_atomic_crtc_for_each_plane(plane, crtc) {
		struct vop2_win *win = to_vop2_win(plane);
		struct vop2_win *main_win;

		win->two_win_mode = false;
		if (!(win->feature & WIN_FEATURE_CLUSTER_SUB))
			continue;
		if (vcstate->splice_mode)
			DRM_ERROR("vp%d %s not supported two win mode at splice mode\n",
				  vp->id, win->name);
		main_win = vop2_find_win_by_phys_id(vop2, win->phys_id);
		cluster.main = main_win;
		cluster.sub = win;
		cluster.splice_mode = false;
		win->two_win_mode = true;
		main_win->two_win_mode = true;
		vop2_setup_cluster_alpha(vop2, &cluster);
		if (abs(main_win->base.state->zpos - win->base.state->zpos) != 1)
			DRM_ERROR("vp%d Cluster%d win0[zpos:%d] must next to win1[zpos:%d]\n",
				  vp->id, cluster.main->phys_id,
				  main_win->base.state->zpos, win->base.state->zpos);
	}

	drm_atomic_crtc_for_each_plane(plane, crtc) {
		struct vop2_win *win = to_vop2_win(plane);
		struct vop2_win *splice_win;
		struct vop2_video_port *old_vp;
		uint8_t old_vp_id;

		/*
		 * Sub win of a cluster will be handled by pre overlay module automatically
		 * win in multi area share the same overlay zorder with it's parent.
		 */
		if ((win->feature & WIN_FEATURE_CLUSTER_SUB) || win->parent)
			continue;
		old_vp_id = ffs(win->vp_mask);
		old_vp_id = (old_vp_id == 0) ? 0 : old_vp_id - 1;
		old_vp = &vop2->vps[old_vp_id];
		old_vp->win_mask &= ~BIT(win->phys_id);
		vp->win_mask |=  BIT(win->phys_id);
		win->vp_mask = BIT(vp->id);
		vpstate = to_vop2_plane_state(plane->state);
		vop2_zpos[nr_layers].win_phys_id = win->phys_id;
		vop2_zpos[nr_layers].zpos = vpstate->zpos;
		vop2_zpos[nr_layers].plane = plane;
		/* plane hdr type init */
		vpstate->hdr_type = vop2_eotf_to_hdr_type(vpstate->eotf);

		rockchip_drm_dbg(vop2->dev, VOP_DEBUG_OVERLAY, "%s active zpos:%d for vp%d from vp%d",
				 win->name, vpstate->zpos, vp->id, old_vp->id);
		/* left and right win may have different number */
		if (vcstate->splice_mode && vop2_zpos_splice) {
			splice_win = vop2_find_win_by_phys_id(vop2, win->splice_win_id);
			splice_win->splice_mode_right = true;
			splice_win->left_win = win;
			win->splice_win = splice_win;

			old_vp_id = ffs(splice_win->vp_mask);
			old_vp_id = (old_vp_id == 0) ? 0 : old_vp_id - 1;
			old_vp = &vop2->vps[old_vp_id];
			old_vp->win_mask &= ~BIT(splice_win->phys_id);
			splice_vp->win_mask |=  BIT(splice_win->phys_id);
			splice_win->vp_mask = BIT(splice_vp->id);
			hdr10_in |= vpstate->eotf == HDMI_EOTF_SMPTE_ST2084 ? true : false;
			vop2_zpos_splice[splice_nr_layers].win_phys_id = splice_win->phys_id;
			vop2_zpos_splice[splice_nr_layers].zpos = vpstate->zpos;
			vop2_zpos_splice[splice_nr_layers].plane = &splice_win->base;
			splice_nr_layers++;
			DRM_DEV_DEBUG(vop2->dev, "%s active zpos:%d for vp%d from vp%d\n",
			     splice_win->name, vpstate->zpos, splice_vp->id, old_vp->id);
		}
		nr_layers++;
	}

	if (vcstate->splice_mode) {
		if (hdr10_in)
			hdr10_at_splice_mode = true;

		splice_vp->hdr10_at_splice_mode = hdr10_at_splice_mode;
	}
	vp->hdr10_at_splice_mode = hdr10_at_splice_mode;

	vp->has_scale_down_layer = false;

	vcstate->hdr_type = vop2_eotf_to_hdr_type(vcstate->eotf);

	rockchip_drm_dbg(vop2->dev, VOP_DEBUG_OVERLAY, "vp%d: %d windows, active layers %d",
			 vp->id, hweight32(vp->win_mask), nr_layers);
	if (nr_layers) {
		vp->nr_layers = nr_layers;

		sort(vop2_zpos, nr_layers, sizeof(vop2_zpos[0]), vop2_zpos_cmp, NULL);

		if (vop2->version == VOP_VERSION_RK3588 && vop2_is_dovi_mode(vp))
			vop2_crtc_update_zpos_for_dovi(crtc, vop2_zpos);

		if (!vp->hdr10_at_splice_mode) {
			if (is_vop3(vop2)) {
				vop3_setup_layer_sel_for_vp(vp, vop2_zpos);
			} else {
				vop2_setup_port_mux(vp);
				vop2_setup_layer_mixer_for_vp(vp, vop2_zpos);
			}
		}

		vp->hdr_en = false;
		vp->hdr_in = false;
		vp->hdr_out = false;
		vp->cgc_en = false;
		vp->sdr2hdr_en = false;

		if (is_vop3(vop2)) {
			if (vp_data->feature & VOP_FEATURE_VIVID_HDR) {
				/*
				 * For platforms after RK3572, sdr2hdr data is placed in
				 * crtc property HDR_EXT_DATA
				 */
				if (vp_data->feature & VOP_FEATURE_CGC)
					vop3_setup_vp_cgc_s2h(vp);
				else
					/*
					 * For RK3528/RK3576 platforms, hdr/hdr2sdr/sdr2hdr data
					 * is in crtc property HDR_EXT_DATA
					 */
					vop3_setup_dynamic_hdr(vp, vop2_zpos[0].win_phys_id);
			}

			/*
			 * For platforms after RK3572, hdr/hdr2sdr/cgc data is placed in each
			 * individual plane property EXT_DATA to support future hdr
			 * capability for every layer.
			 */
			if (vp_data->feature & VOP_FEATURE_CGC)
				vop3_setup_plane_ext_data(vp, vop2_zpos);

			vop3_setup_alpha(vp, vop2_zpos);
			vop3_setup_pipe_dly(vp, vop2_zpos);
		} else {
			if (!vop2_is_dovi_mode(vp))
				vop2_setup_hdr10(vp, vop2_zpos[0].win_phys_id);
			else
				vop2_setup_hdr_dovi(crtc);
			vop2_setup_alpha(vp, vop2_zpos);
			vop2_setup_dly_for_vp(vp);
			vop2_setup_dly_for_window(vp, vop2_zpos);
		}

		if (vcstate->splice_mode) {/* Fixme for VOP3 8K */
			splice_vp->nr_layers = splice_nr_layers;

			sort(vop2_zpos_splice, splice_nr_layers, sizeof(vop2_zpos_splice[0]),
			     vop2_zpos_cmp, NULL);

			vop2_setup_port_mux(vp);
			if (!vp->hdr10_at_splice_mode)
				vop2_setup_layer_mixer_for_vp(splice_vp, vop2_zpos_splice);
			if (!vop2_is_dovi_mode(vp))
				vop2_setup_hdr10(splice_vp, vop2_zpos_splice[0].win_phys_id);
			vop2_setup_alpha(splice_vp, vop2_zpos_splice);
			vop2_setup_dly_for_vp(splice_vp);
			vop2_setup_dly_for_window(splice_vp, vop2_zpos_splice);

			if (vop2->version == VOP_VERSION_RK3588 &&
			    vp->hdr10_at_splice_mode)
				rk3588_vop2_setup_hdr10_splice_layer_mixer(crtc, vop2_zpos, vop2_zpos_splice);
		}
	} else {
		if (!is_vop3(vop2)) {
			vop2_calc_bg_ovl_and_port_mux(vp);
			vop2_setup_dly_for_vp(vp);
			if (vcstate->splice_mode)
				vop2_setup_dly_for_vp(splice_vp);
		} else {
			vop3_setup_pipe_dly(vp, NULL);
		}
	}

	/* The pre alpha overlay of Cluster still need process in one win mode. */
	drm_atomic_crtc_for_each_plane(plane, crtc) {
		struct vop2_win *win = to_vop2_win(plane);
		struct vop2_win *splice_win;

		if (!(win->feature & WIN_FEATURE_CLUSTER_MAIN))
			continue;
		if (win->two_win_mode)
			continue;
		cluster.main = win;
		cluster.sub = NULL;
		cluster.splice_mode = false;
		vop2_setup_cluster_alpha(vop2, &cluster);
		if (vcstate->splice_mode) {
			splice_win = win->splice_win;
			cluster.main = splice_win;
			cluster.splice_mode = true;
			vop2_setup_cluster_alpha(vop2, &cluster);
		}
	}

out:
	kfree(vop2_zpos);
}

static void vop2_bcsh_reg_update(struct rockchip_crtc_state *vcstate,
				 struct vop2_video_port *vp,
				 struct rockchip_bcsh_state *bcsh_state,
				 struct post_csc_coef *r2y_csc_coef,
				 struct post_csc_coef *y2r_csc_coef)
{
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];

	if (vp_data->bcsh_r2y_csc_coe_offset) {
		if (vcstate->post_r2y_en)
			vop2_load_bcsh_csc_coe(vop2, vp_data->bcsh_r2y_csc_coe_offset,
					       r2y_csc_coef);
		if (vcstate->post_y2r_en)
			vop2_load_bcsh_csc_coe(vop2, vp_data->bcsh_y2r_csc_coe_offset,
					       y2r_csc_coef);
	} else {
		VOP_MODULE_SET(vop2, vp, bcsh_r2y_csc_mode, vcstate->post_csc_mode);
		VOP_MODULE_SET(vop2, vp, bcsh_y2r_csc_mode, vcstate->post_csc_mode);
	}

	VOP_MODULE_SET(vop2, vp, bcsh_r2y_en, vcstate->post_r2y_en);
	VOP_MODULE_SET(vop2, vp, bcsh_y2r_en, vcstate->post_y2r_en);
	if (!vcstate->bcsh_en) {
		VOP_MODULE_SET(vop2, vp, bcsh_en, vcstate->bcsh_en);
		return;
	}

	VOP_MODULE_SET(vop2, vp, bcsh_brightness, bcsh_state->brightness);
	VOP_MODULE_SET(vop2, vp, bcsh_contrast, bcsh_state->contrast);
	VOP_MODULE_SET(vop2, vp, bcsh_sat_con,
		       bcsh_state->saturation * bcsh_state->contrast / 0x100);
	VOP_MODULE_SET(vop2, vp, bcsh_sin_hue, bcsh_state->sin_hue);
	VOP_MODULE_SET(vop2, vp, bcsh_cos_hue, bcsh_state->cos_hue);
	VOP_MODULE_SET(vop2, vp, bcsh_out_mode, BCSH_OUT_MODE_NORMAL_VIDEO);
	VOP_MODULE_SET(vop2, vp, bcsh_en, vcstate->bcsh_en);
}

static void vop2_tv_config_update(struct drm_crtc *crtc,
				  struct drm_crtc_state *old_crtc_state)
{
	struct rockchip_crtc_state *vcstate =
			to_rockchip_crtc_state(crtc->state);
	struct rockchip_crtc_state *old_vcstate =
			to_rockchip_crtc_state(old_crtc_state);
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	struct drm_plane *plane;
	struct drm_plane_state *pstate;
	struct post_csc_convert_mode r2y_convert_mode = {};
	struct post_csc_convert_mode y2r_convert_mode = {};
	struct post_csc_coef r2y_csc_coef = {};
	struct post_csc_coef y2r_csc_coef = {};
	bool has_bt2020_plane = false;
	int brightness, contrast, saturation, hue, sin_hue, cos_hue;
	struct rockchip_bcsh_state bcsh_state;

	if (!vcstate->tv_state || vp->bypass_mode)
		return;

	/* post BCSH CSC */
	vcstate->bcsh_en = 0;
	if (vcstate->tv_state->brightness != 50 ||
	    vcstate->tv_state->contrast != 50 ||
	    vcstate->tv_state->saturation != 50 || vcstate->tv_state->hue != 50)
		vcstate->bcsh_en = 1;

	if (!vp_data->regs->bcsh_en.mask) {
		if (vcstate->bcsh_en)
			DRM_DEBUG("VP%d unsupported BCSH\n", vp->id);
		return;
	}

	/*
	 * The BCSH only need to config once except one of the following
	 * condition changed:
	 *   1. tv_state: include brightness,contrast,saturation and hue;
	 *   2. yuv_overlay: it is related to BCSH r2y module;
	 *   3. bcsh_en: control the BCSH module enable or disable state;
	 *   4. bus_format: it is related to BCSH y2r module;
	 *   5. color_encoding: vp colorspace output, it is related to BCSH r2y/y2r module;
	 *   6. color_range: vp color range output, it is related to BCSH r2y/y2r module;
	 */
	if (!memcmp(vcstate->tv_state, &vp->active_tv_state, sizeof(*vcstate->tv_state)) &&
	    vcstate->yuv_overlay == old_vcstate->yuv_overlay &&
	    vcstate->bcsh_en == old_vcstate->bcsh_en &&
	    vcstate->bus_format == old_vcstate->bus_format &&
	    (vp_data->bcsh_r2y_csc_coe_offset &&
	     vcstate->color_encoding == old_vcstate->color_encoding &&
	     vcstate->color_range == old_vcstate->color_range))
		return;

	memcpy(&vp->active_tv_state, vcstate->tv_state, sizeof(*vcstate->tv_state));

	vcstate->post_r2y_en = 0;
	vcstate->post_y2r_en = 0;

	/* The sequence of bcsh csc: r2y_csc --> bcsh --> y2r_csc */
	if (vcstate->bcsh_en) {
		/*
		 * BCSH operates in yuv limited range, input of r2y_csc is always
		 * full range. Therefore, r2y_csc must always be enabled when BCSH
		 * is enabled.
		 */
		if (!vcstate->yuv_overlay || vp_data->bcsh_r2y_csc_coe_offset)
			vcstate->post_r2y_en = 1;
		if (!is_yuv_output(vcstate->bus_format))
			vcstate->post_y2r_en = 1;
		if (vp_data->bcsh_r2y_csc_coe_offset &&
		    (vcstate->color_encoding == DRM_COLOR_YCBCR_BT601 ||
		     vcstate->color_range == DRM_COLOR_YCBCR_FULL_RANGE))
			vcstate->post_y2r_en = 1;
	} else {
		if (!vcstate->yuv_overlay && is_yuv_output(vcstate->bus_format))
			vcstate->post_r2y_en = 1;
		if (vcstate->yuv_overlay && !is_yuv_output(vcstate->bus_format))
			vcstate->post_y2r_en = 1;
		/*
		 * The output of the plane csc will only be BT709 or BT2020 full range,
		 * which means the input to vp post-csc will also only be BT709 or
		 * BT2020 full range. If the output formats of display interfaces
		 * differ, csc is required. RGB in BT601 and BT709 are actually the same,
		 * csc is not required.
		 */
		if (vp_data->bcsh_r2y_csc_coe_offset &&
		    (vcstate->yuv_overlay == is_yuv_output(vcstate->bus_format))) {
			if (!vcstate->yuv_overlay &&
			    (vcstate->color_range != DRM_COLOR_YCBCR_FULL_RANGE))
				vcstate->post_r2y_en = 1;

			if (vcstate->yuv_overlay &&
			    (vcstate->color_encoding == DRM_COLOR_YCBCR_BT601 ||
			     vcstate->color_range != DRM_COLOR_YCBCR_FULL_RANGE))
				vcstate->post_y2r_en = 1;
		}
	}

	if (vp_data->bcsh_r2y_csc_coe_offset) {
		drm_atomic_crtc_for_each_plane(plane, crtc) {
			struct vop2_win *win = to_vop2_win(plane);

			pstate = win->base.state;
			if (pstate->color_encoding == DRM_COLOR_YCBCR_BT2020) {
				has_bt2020_plane = true;
				break;
			}
		}

		if ((has_bt2020_plane && vcstate->color_encoding != DRM_COLOR_YCBCR_BT2020) ||
		    (!has_bt2020_plane && vcstate->color_encoding == DRM_COLOR_YCBCR_BT2020))
			DRM_ERROR("vp%d csc does not support BT2020 colorspace conversion",
				  vp->id);

		if (vcstate->post_r2y_en) {
			r2y_convert_mode.is_input_full_range = true;
			if (vcstate->bcsh_en)
				r2y_convert_mode.is_output_full_range = false;
			else
				r2y_convert_mode.is_output_full_range = vcstate->color_range;

			if (has_bt2020_plane)
				r2y_convert_mode.input_color_encoding = DRM_COLOR_YCBCR_BT2020;
			else
				r2y_convert_mode.input_color_encoding = DRM_COLOR_YCBCR_BT709;

			r2y_convert_mode.output_color_encoding = vcstate->color_encoding;

			r2y_convert_mode.is_input_yuv = vcstate->yuv_overlay;
			if (vcstate->bcsh_en)
				r2y_convert_mode.is_output_yuv = true;
			else
				r2y_convert_mode.is_output_yuv =
					is_yuv_output(vcstate->bus_format);

			r2y_convert_mode.pixel_depth = 8;
			r2y_convert_mode.coef_precision = 10;
			r2y_convert_mode.plat = vop2->version;
			if (vop3_csc_is_r2r_y2y_mode(r2y_convert_mode, NULL)) {
				/* r2y csc supports y2y, but in practice it will not be used. */
				if (!r2y_convert_mode.is_input_yuv)
					r2y_convert_mode.swap_channels = RK_PQ_CSC_V2_R2Y_R2R;
				else
					r2y_convert_mode.swap_channels = RK_PQ_CSC_V2_VP_R2Y_Y2Y;
			} else {
				r2y_convert_mode.swap_channels = 0;
			}

			rockchip_calc_post_csc(NULL, &r2y_csc_coef, &r2y_convert_mode);

			vcstate->post_csc_mode = r2y_convert_mode.csc_mode;
		}

		if (vcstate->post_y2r_en) {
			if (!vcstate->post_r2y_en)
				y2r_convert_mode.is_input_full_range = true;
			else
				y2r_convert_mode.is_input_full_range =
					r2y_convert_mode.is_output_full_range;

			y2r_convert_mode.is_output_full_range = vcstate->color_range;
			y2r_convert_mode.output_color_encoding = vcstate->color_encoding;

			if (!vcstate->post_r2y_en) {
				if (has_bt2020_plane)
					y2r_convert_mode.input_color_encoding =
						DRM_COLOR_YCBCR_BT2020;
				else
					y2r_convert_mode.input_color_encoding =
						DRM_COLOR_YCBCR_BT709;
			} else {
				y2r_convert_mode.input_color_encoding =
					r2y_convert_mode.output_color_encoding;
			}

			y2r_convert_mode.is_input_yuv = true;
			y2r_convert_mode.is_output_yuv = is_yuv_output(vcstate->bus_format);
			y2r_convert_mode.pixel_depth = 8;
			y2r_convert_mode.coef_precision = 10;
			y2r_convert_mode.plat = vop2->version;
			if (vop3_csc_is_r2r_y2y_mode(y2r_convert_mode, NULL)) {
				/* If input/output are rgb and bcsh is enabled, y2r csc do r2r */
				if (!y2r_convert_mode.is_input_yuv)
					y2r_convert_mode.swap_channels = RK_PQ_CSC_V2_VP_Y2R_R2R;
				else
					y2r_convert_mode.swap_channels = RK_PQ_CSC_V2_Y2R_Y2Y;
			} else {
				y2r_convert_mode.swap_channels = RK_PQ_CSC_SWAP_NONE;
			}

			rockchip_calc_post_csc(NULL, &y2r_csc_coef, &y2r_convert_mode);
			vcstate->post_csc_y2r_mode = y2r_convert_mode.csc_mode;
		}
	} else {
		/*
		 * If use bt601 full range csc mode, the brightness will be attenuated
		 * when do r2y and y2r without any brightness, contrast, saturation adjust.
		 * So use DRM_COLOR_YCBCR_LIMITED_RANGE here.
		 */
		vcstate->post_csc_mode = vop2_convert_csc_mode(vcstate->color_encoding,
							       DRM_COLOR_YCBCR_LIMITED_RANGE,
							       CSC_10BIT_DEPTH);
	}

	if (vp_data->feature & VOP_FEATURE_OUTPUT_10BIT)
		brightness = interpolate(0, -128, 100, 127,
					 vcstate->tv_state->brightness);
	else
		brightness = interpolate(0, -32, 100, 31,
					 vcstate->tv_state->brightness);
	contrast = interpolate(0, 0, 100, 511, vcstate->tv_state->contrast);
	saturation = interpolate(0, 0, 100, 511, vcstate->tv_state->saturation);
	/*
	 * BCSH uses clockwise as positive hue angle while CSC uses
	 * counter-clockwise. Unify to counter-clockwise as positive
	 * direction: invert the configured hue parameter for BCSH.
	 */
	hue = interpolate(0, 30, 100, -30, vcstate->tv_state->hue);

	/*
	 *  a:[-30~0]:
	 *    sin_hue = 0x100 - sin(a)*256;
	 *    cos_hue = cos(a)*256;
	 *  a:[0~30]
	 *    sin_hue = sin(a)*256;
	 *    cos_hue = cos(a)*256;
	 */
	sin_hue = fixp_sin32(hue) >> 23;
	cos_hue = fixp_cos32(hue) >> 23;

	bcsh_state.brightness = brightness;
	bcsh_state.contrast = contrast;
	bcsh_state.saturation = saturation;
	bcsh_state.sin_hue = sin_hue;
	bcsh_state.cos_hue = cos_hue;

	vop2_bcsh_reg_update(vcstate, vp, &bcsh_state, &r2y_csc_coef, &y2r_csc_coef);
	if (vcstate->splice_mode) {
		const struct vop2_video_port_data *vp_data = &vop2->data->vp[vp->id];
		struct vop2_video_port *splice_vp = &vop2->vps[vp_data->splice_vp_id];

		vop2_bcsh_reg_update(vcstate, splice_vp, &bcsh_state, &r2y_csc_coef,
				     &y2r_csc_coef);
	}
}

static void vop3_post_csc_config(struct drm_crtc *crtc, struct post_acm *acm, struct post_csc *csc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct vop2 *vop2 = vp->vop2;
	struct drm_plane *plane;
	struct drm_plane_state *pstate, *max_yuv_pstate = NULL;
	struct vop2_plane_state *vpstate;
	struct post_csc_coef csc_coef = {};
	struct post_csc_convert_mode convert_mode = {};
	struct post_csc_convert_mode r2y_convert_mode = {};
	struct drm_rect *dest;
	struct hdr_extend *extend_data;
	struct rk_plane_extend_data *win_ext_data;
	bool acm_enable;
	bool post_r2y_en = false;
	bool post_csc_en = false;
	bool post_r2r_en = false;
	bool post_y2y_en = false;
	bool post_scl_enabled = false;
	bool rgb_limited_plane = false;
	bool r2y_csc_supported = false;
	bool has_bt2020_plane = false;
	bool cgc_enabled = false;
	int range_type;
	u64 max_yuv_plane = 0, plane_area;
	enum drm_color_encoding max_yuv_plane_color_encoding = DRM_COLOR_YCBCR_BT601;

	vcstate->post_r2y_en = false;
	vcstate->post_y2r_en = false;

	if (vp->bypass_mode)
		return;

	if (vcstate->left_margin != 100 || vcstate->right_margin != 100 ||
	    vcstate->top_margin != 100 || vcstate->bottom_margin != 100)
		post_scl_enabled = true;

	if (!vp->regs->acm_r2y_mode.mask)
		r2y_csc_supported = true;

	if (vcstate->hdr_ext_data) {
		extend_data = (struct hdr_extend *)vcstate->hdr_ext_data->data;
		if ((extend_data->hdr_type & RK_HDR_CGC_S2H_MASK))
			cgc_enabled = true;
	}

	drm_atomic_crtc_for_each_plane(plane, crtc) {
		struct vop2_win *win = to_vop2_win(plane);

		pstate = win->base.state;
		vpstate = to_vop2_plane_state(pstate);
		dest = &vpstate->dest;

		if (pstate->color_encoding == DRM_COLOR_YCBCR_BT2020)
			has_bt2020_plane = true;

		if (vpstate->ext_data) {
			win_ext_data = (struct rk_plane_extend_data *)vpstate->ext_data->data;
			if (win_ext_data->type == RK_PLANE_EXTEND_DATA_CGC ||
			    win_ext_data->type == RK_PLANE_EXTEND_DATA_HDR)
				cgc_enabled = true;
			else
				DRM_ERROR("rk plane extend_data type %d is unsupported\n",
					  win_ext_data->type);
		}

		if (!pstate->fb->format->is_yuv &&
		    pstate->color_range != DRM_COLOR_YCBCR_FULL_RANGE)
			rgb_limited_plane = true;

		if (pstate->fb->format->is_yuv) {
			plane_area = drm_rect_width(dest) * drm_rect_height(dest);
			/* find yuv plane with largest area */
			if (max_yuv_plane < plane_area) {
				max_yuv_plane = plane_area;
				max_yuv_plane_color_encoding = pstate->color_encoding;
				max_yuv_pstate = pstate;
			}
		}
	}

	if (!acm)
		acm_enable = false;
	else
		acm_enable = acm->acm_enable;

	/*
	 * RK3576:
	 * overlay -> sharp -> r2y -> acm -> y2r
	 * RK3538/RK3572:
	 * overlay -> r2y -> sharp -> acm -> y2r
	 */
	if (acm_enable || (vop2->version != VOP_VERSION_RK3576 && post_sharp_enabled(crtc))) {
		if (!vcstate->yuv_overlay)
			post_r2y_en = true;

		/* do y2r in csc module */
		if (!is_yuv_output(vcstate->bus_format))
			post_csc_en = true;
	} else {
		if (!vcstate->yuv_overlay && is_yuv_output(vcstate->bus_format))
			post_r2y_en = true;

		/* do y2r in csc module */
		if (vcstate->yuv_overlay && !is_yuv_output(vcstate->bus_format))
			post_csc_en = true;
	}

	if (csc && csc->csc_enable)
		post_csc_en = true;

	if (r2y_csc_supported) {
		if (!vcstate->yuv_overlay) {
			r2y_convert_mode.is_input_yuv = false;
			if (!post_r2y_en) {
				/* do rgb range and colorspace convert in r2y */
				if (vcstate->color_range != DRM_COLOR_YCBCR_FULL_RANGE ||
				    (vcstate->color_encoding != DRM_COLOR_YCBCR_BT709 &&
				     !has_bt2020_plane))
					post_r2r_en = true;
			}
		} else {
			r2y_convert_mode.is_input_yuv = true;
			if (vcstate->color_range != DRM_COLOR_YCBCR_FULL_RANGE &&
			    is_yuv_output(vcstate->bus_format) && post_scl_enabled)
				post_y2y_en = true;
		}

		r2y_convert_mode.is_input_full_range = true;

		/*
		 * If cgc is enabled, cgc will convert colorspace to the
		 * output colorspace of interface, that is, the input colorspace
		 * of the acm is equal to the colorspace of interface.
		 * If cgc is not enabled and the plane colorspace is bt2020(hdr bypass scenario),
		 * the acm input colorspace is bt2020.
		 * In all other scenarios, the csc of the layer is output in bt709 colorspace.
		 */
		if (cgc_enabled)
			r2y_convert_mode.input_color_encoding = vcstate->color_encoding;
		else if (has_bt2020_plane)
			r2y_convert_mode.input_color_encoding = DRM_COLOR_YCBCR_BT2020;
		else
			r2y_convert_mode.input_color_encoding = DRM_COLOR_YCBCR_BT709;

		if (post_r2y_en)
			r2y_convert_mode.is_output_yuv = true;
		else
			r2y_convert_mode.is_output_yuv = r2y_convert_mode.is_input_yuv;

		/*
		 * If input is rgb, output range of r2y csc is
		 * euqual to the display interface. If input is
		 * yuv, range convert is done in y2r csc.
		 */
		if (post_r2r_en || post_r2y_en || post_y2y_en)
			r2y_convert_mode.is_output_full_range = vcstate->color_range;
		else
			r2y_convert_mode.is_output_full_range =
				r2y_convert_mode.is_input_full_range;

		/* r2y csc do r2y and r2r range convert */
		if (post_r2y_en || post_r2r_en)
			r2y_convert_mode.output_color_encoding = vcstate->color_encoding;
		else
			r2y_convert_mode.output_color_encoding =
				r2y_convert_mode.input_color_encoding;

		r2y_convert_mode.pixel_depth = 10;
		r2y_convert_mode.coef_precision = 10;
		r2y_convert_mode.plat = vop2->version;

		if (vop3_csc_is_r2r_y2y_mode(r2y_convert_mode, NULL)) {
			/* r2y csc supports y2y, but in practice it will not be used. */
			if (!r2y_convert_mode.is_input_yuv)
				r2y_convert_mode.swap_channels = RK_PQ_CSC_V2_R2Y_R2R;
			else
				r2y_convert_mode.swap_channels = RK_PQ_CSC_V2_VP_R2Y_Y2Y;
		} else {
			r2y_convert_mode.swap_channels = 0;
		}
	}

	if (r2y_csc_supported) {
		if (post_r2y_en || post_r2r_en) {
			rockchip_calc_post_csc(NULL, &csc_coef, &r2y_convert_mode);
			vcstate->post_csc_mode = r2y_convert_mode.csc_mode;
			VOP_MODULE_SET(vop2, vp, acm_r2y_coe00, csc_coef.csc_coef00);
			VOP_MODULE_SET(vop2, vp, acm_r2y_coe01, csc_coef.csc_coef01);
			VOP_MODULE_SET(vop2, vp, acm_r2y_coe02, csc_coef.csc_coef02);
			VOP_MODULE_SET(vop2, vp, acm_r2y_coe10, csc_coef.csc_coef10);
			VOP_MODULE_SET(vop2, vp, acm_r2y_coe11, csc_coef.csc_coef11);
			VOP_MODULE_SET(vop2, vp, acm_r2y_coe12, csc_coef.csc_coef12);
			VOP_MODULE_SET(vop2, vp, acm_r2y_coe20, csc_coef.csc_coef20);
			VOP_MODULE_SET(vop2, vp, acm_r2y_coe21, csc_coef.csc_coef21);
			VOP_MODULE_SET(vop2, vp, acm_r2y_coe22, csc_coef.csc_coef22);
			VOP_MODULE_SET(vop2, vp, acm_r2y_offset0, csc_coef.csc_dc0);
			VOP_MODULE_SET(vop2, vp, acm_r2y_offset1, csc_coef.csc_dc1);
			VOP_MODULE_SET(vop2, vp, acm_r2y_offset2, csc_coef.csc_dc2);
			VOP_MODULE_SET(vop2, vp, acm_r2y_en, 1);
			vcstate->post_r2y_en = true;
		} else {
			VOP_MODULE_SET(vop2, vp, acm_r2y_en, 0);
		}
	} else {
		vcstate->post_csc_mode = vop2_convert_csc_mode(vcstate->color_encoding,
							       vcstate->color_range,
							       CSC_13BIT_DEPTH);
		VOP_MODULE_SET(vop2, vp, acm_r2y_mode, vcstate->post_csc_mode);
		VOP_MODULE_SET(vop2, vp, acm_r2y_en, post_r2y_en ? 1 : 0);
		vcstate->post_r2y_en = post_r2y_en;
	}

	/* ready to config post y2r csc */
	if (vcstate->yuv_overlay || post_r2y_en)
		convert_mode.is_input_yuv = true;

	if (is_yuv_output(vcstate->bus_format))
		convert_mode.is_output_yuv = true;

	if (r2y_csc_supported) {
		convert_mode.is_input_full_range = r2y_convert_mode.is_output_full_range;
	} else if (post_r2y_en) {
		convert_mode.is_input_full_range =
			vop2_is_full_range_csc_mode(vcstate->post_csc_mode);
	} else if (vp->has_dci_enabled_win) {
		convert_mode.is_input_full_range = true;
	} else if (!vcstate->yuv_overlay) {
		/* if there are yuv planes, choose max plane's range */
		if (max_yuv_pstate) {
			/* Todo RGB limit range plane */
			convert_mode.is_input_full_range = true;
		} else {
			if (rgb_limited_plane)
				convert_mode.is_input_full_range = false;
			else
				convert_mode.is_input_full_range = true;
		}
	} else {
		/* yuv overlay range is limited */
		convert_mode.is_input_full_range = false;
	}

	convert_mode.is_output_full_range = vcstate->color_range;
	convert_mode.output_color_encoding = vcstate->color_encoding;
	/*
	 * When the post R2Y is enabled, the post Y2R input is the post R2Y
	 * YUV output, so the input color encoding must be the post R2Y output
	 * encoding, that is vcstate->color_encoding. The same holds when the
	 * r2y csc is supported, where it is taken from r2y_convert_mode.
	 * Otherwise the post Y2R input comes from the plane csc. With only
	 * rgb planes, the plane csc only supports limited range under bt709,
	 * so its colorspace is selected as bt601 and input_color_encoding is
	 * consistent with it, which is DRM_COLOR_YCBCR_BT601. If there are
	 * any yuv planes, value of post-csc input_color_encoding selects the
	 * value of the yuv plane with the largest area.
	 */
	if (r2y_csc_supported)
		convert_mode.input_color_encoding = r2y_convert_mode.output_color_encoding;
	else if (post_r2y_en)
		convert_mode.input_color_encoding = vcstate->color_encoding;
	else if (!max_yuv_pstate)
		convert_mode.input_color_encoding = DRM_COLOR_YCBCR_BT601;
	else
		convert_mode.input_color_encoding = max_yuv_plane_color_encoding;

	convert_mode.pixel_depth = 10;
	convert_mode.coef_precision = 10;
	convert_mode.plat = vop2->version;

	if (vop3_csc_is_r2r_y2y_mode(convert_mode, csc)) {
		if (vop2->version >= VOP_VERSION_RK3572) {
			/* If input/output are rgb and bcsh is enabled, y2r csc do r2r */
			if (!convert_mode.is_input_yuv)
				convert_mode.swap_channels = RK_PQ_CSC_V2_VP_Y2R_R2R;
			else
				convert_mode.swap_channels = RK_PQ_CSC_V2_Y2R_Y2Y;
		} else {
			convert_mode.swap_channels = RK_PQ_CSC_V1_SWAP;

		}

		post_csc_en = true;
	} else {
		convert_mode.swap_channels = RK_PQ_CSC_SWAP_NONE;
	}

	convert_mode.pixel_depth = 10;
	convert_mode.coef_precision = 10;
	convert_mode.swap_channels = 1;
	convert_mode.plat = vop2->version;

	if (post_csc_en) {
		rockchip_calc_post_csc(csc, &csc_coef, &convert_mode);
		vcstate->post_csc_y2r_mode = convert_mode.csc_mode;
		VOP_MODULE_SET(vop2, vp, csc_coe00, csc_coef.csc_coef00);
		VOP_MODULE_SET(vop2, vp, csc_coe01, csc_coef.csc_coef01);
		VOP_MODULE_SET(vop2, vp, csc_coe02, csc_coef.csc_coef02);
		VOP_MODULE_SET(vop2, vp, csc_coe10, csc_coef.csc_coef10);
		VOP_MODULE_SET(vop2, vp, csc_coe11, csc_coef.csc_coef11);
		VOP_MODULE_SET(vop2, vp, csc_coe12, csc_coef.csc_coef12);
		VOP_MODULE_SET(vop2, vp, csc_coe20, csc_coef.csc_coef20);
		VOP_MODULE_SET(vop2, vp, csc_coe21, csc_coef.csc_coef21);
		VOP_MODULE_SET(vop2, vp, csc_coe22, csc_coef.csc_coef22);
		VOP_MODULE_SET(vop2, vp, csc_offset0, csc_coef.csc_dc0);
		VOP_MODULE_SET(vop2, vp, csc_offset1, csc_coef.csc_dc1);
		VOP_MODULE_SET(vop2, vp, csc_offset2, csc_coef.csc_dc2);

		range_type = csc_coef.range_type ? 0 : 1;
		range_type <<= convert_mode.is_input_yuv ? 0 : 1;
		VOP_MODULE_SET(vop2, vp, csc_mode, range_type);
	}

	vcstate->post_y2r_en = post_csc_en;
	VOP_MODULE_SET(vop2, vp, csc_en, post_csc_en ? 1 : 0);
}

static void vop3_post_acm_config(struct drm_crtc *crtc, struct post_acm *acm)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct vop2 *vop2 = vp->vop2;
	struct drm_display_mode *adjusted_mode = &crtc->state->adjusted_mode;
	s16 *lut_y;
	s16 *lut_h;
	s16 *lut_s;
	u32 value;
	int i;

	writel(0, vop2->acm_res.regs + RK3528_ACM_CTRL);
	VOP_MODULE_SET(vop2, vp, acm_bypass_en, 0);

	if (!acm || !acm->acm_enable || vp->bypass_mode) {
		vcstate->acm_en = false;
		return;
	}

	if (vop2->version == VOP_VERSION_RK3528) {
		/*
		 * If acm update parameters, it need disable acm in the first frame,
		 * then update parameters and enable acm in second frame.
		 */
		vop2_cfg_done(crtc);
		readx_poll_timeout(readl, vop2->acm_res.regs + RK3528_ACM_CTRL, value, !value,
				   200, 50000);
	}

	value = RK3528_ACM_ENABLE + ((adjusted_mode->hdisplay & 0xfff) << 8) +
		((adjusted_mode->vdisplay & 0xfff) << 20);
	writel(value, vop2->acm_res.regs + RK3528_ACM_CTRL);


	writel(1, vop2->acm_res.regs + RK3528_ACM_FETCH_START);

	value = (acm->y_gain & 0x3ff) + ((acm->h_gain << 10) & 0xffc00) +
		((acm->s_gain << 20) & 0x3ff00000);
	writel(value, vop2->acm_res.regs + RK3528_ACM_DELTA_RANGE);

	lut_y = &acm->gain_lut_hy[0];
	lut_h = &acm->gain_lut_hy[ACM_GAIN_LUT_HY_LENGTH];
	lut_s = &acm->gain_lut_hy[ACM_GAIN_LUT_HY_LENGTH * 2];
	for (i = 0; i < ACM_GAIN_LUT_HY_LENGTH; i++) {
		value = (lut_y[i] & 0xff) + ((lut_h[i] << 8) & 0xff00) +
			((lut_s[i] << 16) & 0xff0000);
		writel(value, vop2->acm_res.regs + RK3528_ACM_YHS_DEL_HY_SEG0 + (i << 2));
	}

	lut_y = &acm->gain_lut_hs[0];
	lut_h = &acm->gain_lut_hs[ACM_GAIN_LUT_HS_LENGTH];
	lut_s = &acm->gain_lut_hs[ACM_GAIN_LUT_HS_LENGTH * 2];
	for (i = 0; i < ACM_GAIN_LUT_HS_LENGTH; i++) {
		value = (lut_y[i] & 0xff) + ((lut_h[i] << 8) & 0xff00) +
			((lut_s[i] << 16) & 0xff0000);
		writel(value, vop2->acm_res.regs + RK3528_ACM_YHS_DEL_HS_SEG0 + (i << 2));
	}

	lut_y = &acm->delta_lut_h[0];
	lut_h = &acm->delta_lut_h[ACM_DELTA_LUT_H_LENGTH];
	lut_s = &acm->delta_lut_h[ACM_DELTA_LUT_H_LENGTH * 2];
	for (i = 0; i < ACM_DELTA_LUT_H_LENGTH; i++) {
		value = (lut_y[i] & 0x3ff) + ((lut_h[i] << 12) & 0xff000) +
			((lut_s[i] << 20) & 0x3ff00000);
		writel(value, vop2->acm_res.regs + RK3528_ACM_YHS_DEL_HGAIN_SEG0 + (i << 2));
	}

	writel(1, vop2->acm_res.regs + RK3528_ACM_FETCH_DONE);
	vcstate->acm_en = true;
}

static void vop2_post_sharp_config(struct drm_crtc *crtc)
{
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct post_sharp *post_sharp;
	struct sharp_regs_v1 *regs_v1;
	struct sharp_regs_v2 *regs_v2;
	u32 *regs;
	u32 sharp_regs_len;
	int i;

	if (vp->sharp_disabled)
		return;

	/*
	 * rk3538/rk3572 must disable sharp when all win is disabled, Otherwise
	 * will display unexpected horizontal stripes.
	 */
	if ((!vp->enabled_win_mask && (vop2->version >= VOP_VERSION_RK3572)) || vp->bypass_mode) {
		writel(0x0, vop2->sharp_res.regs);
		vcstate->sharp_en = false;

		return;
	}

	if (vop2_is_left_right_or_odd_even_mode(vcstate)) {
		if (post_sharp_enabled(crtc))
			DRM_WARN("split is enabled, can't enable sharp\n");

		vcstate->sharp_en = false;
		return;
	}

	if (vop2->version == VOP_VERSION_RK3576) {
		/*
		 * sharp work in yuv color space, if it is rgb
		 * overlay sharp shouldn't be enabled
		 */
		if (!vcstate->yuv_overlay || !post_sharp_enabled(crtc)) {
			/*
			 * Only disable all submodule when sharp turn off,
			 * keep sw_sharp_enable always on
			 */
			if (vop2->sharp_res.regs)
				writel(0x1, vop2->sharp_res.regs);
			vcstate->sharp_en = false;
			return;
		}
	} else if (!post_sharp_enabled(crtc)) {
		if (vop2->sharp_res.regs)
			writel(0, vop2->sharp_res.regs);
		vcstate->sharp_en = false;
		return;
	}

	post_sharp = (struct post_sharp *)vcstate->post_sharp_data->data;
	if (post_sharp->plat == VOP_VERSION_RK3576 || post_sharp->plat == VOP_VERSION_RK3538) {
		regs_v1 = &post_sharp->regs_v1;
		sharp_regs_len = ARRAY_SIZE(regs_v1->regs);
		regs = regs_v1->regs;
	} else {
		regs_v2 = &post_sharp->regs_v2;
		sharp_regs_len = ARRAY_SIZE(regs_v2->regs);
		regs = regs_v2->regs;
	}

	for (i = 0; i < sharp_regs_len; i++)
		writel(regs[i], vop2->sharp_res.regs + i * 4);

	vcstate->sharp_en = true;
}

static void vop3_get_csc_info_from_bcsh(struct rockchip_crtc_state *vcstate,
					struct post_csc *csc_info)
{
	csc_info->r_gain = 256;
	csc_info->g_gain = 256;
	csc_info->b_gain = 256;
	csc_info->r_offset = 256;
	csc_info->g_offset = 256;
	csc_info->b_offset = 256;
	if (vcstate->tv_state->brightness == 50 && vcstate->tv_state->contrast == 50 &&
	    vcstate->tv_state->saturation == 50 && vcstate->tv_state->hue == 50) {
		csc_info->csc_enable = false;
		csc_info->brightness = 256;
		csc_info->contrast = 256;
		csc_info->saturation = 256;
		csc_info->hue = 256;
	} else {
		csc_info->csc_enable = true;
		csc_info->brightness = vcstate->tv_state->brightness * 511 / 100;
		csc_info->contrast = vcstate->tv_state->contrast * 511 / 100;
		csc_info->saturation = vcstate->tv_state->saturation * 511 / 100;
		csc_info->hue = vcstate->tv_state->hue * 511 / 100;
	}
}

static void vop2_cfg_update(struct drm_crtc *crtc,
			    struct drm_crtc_state *old_crtc_state)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	struct vop2_video_port *splice_vp = &vop2->vps[vp_data->splice_vp_id];
	struct post_csc default_csc_info;
	uint32_t val;
	uint32_t r, g, b;

	spin_lock(&vop2->reg_lock);

	vop2_post_color_swap(crtc);

	vop2_dither_setup(vcstate, crtc);
	if (vcstate->splice_mode)
		vop2_dither_setup(vcstate, &splice_vp->rockchip_crtc.crtc);

	vop2_tv_config_update(crtc, old_crtc_state);

	if (vp_data->feature & VOP_FEATURE_DOVI)
		vop2_dovi_enable(crtc);
	if (vop2_is_dovi_mode(vp) && vp->enabled_win_mask) {
		vop2_dovi_mode_config(crtc);
		vop2_load_dovi_coe_table(crtc);
	}

	spin_unlock(&vop2->reg_lock);

	if (vp_data->feature & VOP_FEATURE_POST_CSC) {
		if (vp->csc_info.csc_enable) {
			vop3_post_csc_config(crtc, &vp->acm_info, &vp->csc_info);
		} else {
			vop3_get_csc_info_from_bcsh(vcstate, &default_csc_info);
			vop3_post_csc_config(crtc, &vp->acm_info, &default_csc_info);
		}
	}

	if ((vp_data->feature & VOP_FEATURE_POST_ACM) && vp->acm_state_changed &&
	    !vp->mcu_timing.mcu_pix_total)
		vop3_post_acm_config(crtc, &vp->acm_info);

	if (vp_data->feature & VOP_FEATURE_OVERSCAN)
		/* yuv_overlay was recomputed by atomic_begin() for this commit */
		vop2_post_config(crtc, vcstate->yuv_overlay);

	/*
	 * userspace specified background.
	 */
	if (vcstate->background) {
		r = (vcstate->background & 0xff0000) >> 16;
		g = (vcstate->background & 0xff00) >> 8;
		b = (vcstate->background & 0xff);
		r <<= 2;
		g <<= 2;
		b <<= 2;
		val = (r << 20) | (g << 10) | b;
	} else {
		if (vop2->version <= VOP_VERSION_RK3576) {
			if (vcstate->yuv_overlay)
				val = 0x20010200;/* limit range */
			else
				val = 0;
		} else {
			if (vp->enabled_win_mask) {/* background connector at bg_mix */
				if (vcstate->yuv_overlay)
					val = 0x20000200;/* full range */
				else
					val = 0;
			} else {/* background connector after r2y->post_scale */
				if (vcstate->post_y2r_en || vcstate->acm_en ||
				    is_yuv_output(vcstate->bus_format))
					val = 0x20000200;/* full range */
				else
					val = 0;
			}
		}
	}

	/*
	 * When RK3588 dolby core is enabled and no layer is enabled, it is
	 * necessary to ensure that a normal black screen image is displayed
	 * by enabling DSP_BG_DISPLAY_EN.
	 */
	if (vop2->version == VOP_VERSION_RK3588) {
		if (vop2_is_dovi_mode(vp) && !vp->enabled_win_mask)
			val |= RK3588_VP0_DSP_BG_DISPLAY_EN;
	}

	VOP_MODULE_SET(vop2, vp, dsp_background, val);
	VOP_MODULE_SET(vop2, vp, overlay_mode, vcstate->yuv_overlay);
	if (vcstate->splice_mode) {
		VOP_MODULE_SET(vop2, splice_vp, dsp_background, val);
		VOP_MODULE_SET(vop2, splice_vp, overlay_mode, vcstate->yuv_overlay);
	}
	/* From rk3538/rk3572, the WIN CSC will convert the data to YUV full range
	 * when at yuv overlay mode.
	 */
	VOP_MODULE_SET(vop2, vp, yuv_full_range_overlay_mode, 1);
}

static void vop2_sleep_scan_line_time(struct vop2_video_port *vp, int scan_line)
{
	struct vop2 *vop2 = vp->vop2;
	struct drm_display_mode *mode = &vp->rockchip_crtc.crtc.state->adjusted_mode;

	if (scan_line <= 0)
		return;

	if (IS_ENABLED(CONFIG_HIGH_RES_TIMERS) &&
	    (!IS_ENABLED(CONFIG_NO_GKI) || (hrtimer_resolution != LOW_RES_NSEC))) {
		u16 htotal = VOP_MODULE_GET(vop2, vp, htotal_pw) >> 16;
		u32 linedur_ns = div_u64((u64) htotal * 1000000, mode->crtc_clock);
		u64 sleep_time = linedur_ns * scan_line;

		sleep_time = div_u64((sleep_time + 1000), 1000);
		if (sleep_time > 200)
			usleep_range(sleep_time, sleep_time);
	}
}

/*
 * return scan timing from FS to the assigned wait line
 */
static void vop2_wait_for_scan_timing_max_to_assigned_line(struct vop2_video_port *vp,
							   u32 current_line,
							   u32 wait_line)

{
	struct vop2 *vop2 = vp->vop2;
	u32 vcnt;
	int ret;
	u16 vtotal = VOP_MODULE_GET(vop2, vp, dsp_vtotal);
	int delta_line = vtotal - current_line;

	vop2_sleep_scan_line_time(vp, delta_line);
	if (vop2_read_vcnt(vp) < wait_line)
		return;

	ret = readx_poll_timeout_atomic(vop2_read_vcnt, vp, vcnt,
					vcnt < wait_line, VOP2_READ_POLL_DELAY_US, 50 * 1000);
	if (ret)
		DRM_DEV_ERROR(vop2->dev, "wait scan timing from FS to the assigned wait line: %d, vcnt:%d, ret:%d\n",
			      wait_line, vcnt, ret);
}

/*
 * return scan timing from the assigned wait line
 */
static void vop2_wait_for_scan_timing_from_the_assigned_line(struct vop2_video_port *vp,
							     u32 current_line,
							     u32 wait_line)
{
	struct vop2 *vop2 = vp->vop2;
	u32 vcnt;
	int ret;
	int delta_line = wait_line - current_line;

	vop2_sleep_scan_line_time(vp, delta_line);
	if (vop2_read_vcnt(vp) > wait_line)
		return;

	ret = readx_poll_timeout_atomic(vop2_read_vcnt, vp, vcnt,
					vcnt > wait_line, VOP2_READ_POLL_DELAY_US, 50 * 1000);
	if (ret)
		DRM_DEV_ERROR(vop2->dev, "wait scan timing from the assigned wait line: %d, vcnt:%d, ret:%d\n",
			      wait_line, vcnt, ret);
}

static void vop2_crtc_atomic_flush(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);
	struct drm_crtc_state *old_cstate = drm_atomic_get_old_crtc_state(state, crtc);
	struct drm_atomic_state *old_state = old_cstate->state;
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	struct drm_plane_state *old_pstate;
	struct drm_plane *plane;
	unsigned long flags;
	int i, ret;
	struct vop2_wb *wb = &vop2->wb;
	struct drm_writeback_connector *wb_conn = &wb->conn;
	struct drm_connector_state *conn_state = wb_conn->base.state;
	bool wb_mode = conn_state && conn_state->writeback_job && conn_state->writeback_job->fb;
	bool dovi_mode = vop2_is_dovi_mode(vp) && vp->enabled_win_mask;
	bool wb_oneframe_mode = false;

	if (vop2->wb.regs)
		wb_oneframe_mode = VOP_MODULE_GET(vop2, wb, one_frame_mode);
#if defined(CONFIG_ROCKCHIP_DRM_DEBUG)
	if (vp->rockchip_crtc.vop_dump_status == DUMP_KEEP ||
	    vp->rockchip_crtc.vop_dump_times > 0) {
		rockchip_drm_crtc_dump_plane_buffer(crtc);
		vp->rockchip_crtc.vop_dump_times--;
	}
#endif

	if ((wb_mode && !wb_oneframe_mode) || dovi_mode) {
	/**
	 * Avoid commit time close to vsync when enable writeback or dovi mode.
	 * For writeback may be lost writeback frame when close to vsync,
	 * For dovi mode may be appear dovi config and plane config take effect
	 * at different frame.
	 */
		u16 vtotal = VOP_MODULE_GET(vop2, vp, dsp_vtotal);
		u32 current_line = vop2_read_vcnt(vp);

		if (current_line > vtotal * 7 >> 3)
			vop2_wait_for_scan_timing_max_to_assigned_line(vp, current_line, vtotal * 7 >> 3);

		current_line = vop2_read_vcnt(vp);
		if (current_line < vtotal >> 3)
			vop2_wait_for_scan_timing_from_the_assigned_line(vp, current_line, vtotal >> 3);
	}

	/*
	 * In some cases(such as seamless hdr switching) the crtc
	 * atomic enable will not be run, but vop output mode may
	 * also be modified. So vop2_crtc_setup_output_mode must
	 * be call in crtc atomic flush
	 */
	vop2_crtc_setup_output_mode(crtc);

	vop2_cfg_update(crtc, old_cstate);

	if (!vop2->is_iommu_enabled) {
		enum rockchip_drm_vop_aclk_mode aclk_mode = vop2->aclk_mode;
		bool enter_vop_aclk_reset_mode = false;

		if (vcstate->mode_update)
			VOP_CTRL_SET(vop2, dma_stop, 1);
		if (vop2->aclk_mode_rate[ROCKCHIP_VOP_ACLK_RESET_MODE] &&
		    clk_get_rate(vop2->aclk) > vop2->aclk_mode_rate[ROCKCHIP_VOP_ACLK_RESET_MODE]) {
			vop2_set_aclk_rate(crtc, ROCKCHIP_VOP_ACLK_RESET_MODE, NULL);
			enter_vop_aclk_reset_mode = true;
		}
		ret = rockchip_drm_dma_attach_device(vop2->drm_dev, vop2->dev);
		if (enter_vop_aclk_reset_mode)
			vop2_set_aclk_rate(crtc, aclk_mode, NULL);
		if (ret) {
			vop2->is_iommu_enabled = false;
			vop2_disable_all_planes_for_crtc(crtc);
			DRM_DEV_ERROR(vop2->dev, "vp%d failed to attach dma mapping, %d\n", vp->id, ret);
		} else {
			vop2->is_iommu_enabled = true;
			VOP_CTRL_SET(vop2, dma_stop, 0);
		}
	}


	if (crtc->state->color_mgmt_changed || crtc->state->active_changed) {
		if (crtc->state->gamma_lut || vp->gamma_lut) {
			if (crtc->state->gamma_lut)
				vp->gamma_lut = crtc->state->gamma_lut->data;
			vop2_crtc_atomic_gamma_set(crtc, crtc->state);
		}
		if (vcstate->cubic_lut_data || vp->cubic_lut) {
			if (vcstate->cubic_lut_data)
				vp->cubic_lut = vcstate->cubic_lut_data->data;
			vop2_crtc_atomic_cubic_lut_set(crtc, crtc->state);
		}
	} else {
		VOP_MODULE_SET(vop2, vp, cubic_lut_update_en, 0);
	}

	if (vp_data->feature & VOP_FEATURE_POST_SHARP)
		vop2_post_sharp_config(crtc);

	if (vcstate->line_flag)
		vop2_crtc_enable_line_flag_event(crtc, vcstate->line_flag);
	else
		vop2_crtc_disable_line_flag_event(crtc);

	if (vop2->version == VOP_VERSION_RK3588 || vop2->version == VOP_VERSION_RK3576 ||
	    vop2->version == VOP_VERSION_RK3572)
		vop2_crtc_update_vrr(crtc);

	spin_lock_irqsave(&vop2->irq_lock, flags);
	vop2_wb_commit(crtc);
	vop2_cfg_done(crtc);
	vp->win_cfg_done_bits = 0;

	if (vp->mcu_timing.mcu_pix_total)
		VOP_MODULE_SET(vop2, vp, mcu_hold_mode, 0);

	vp->rockchip_crtc.frame_count++;
	spin_unlock_irqrestore(&vop2->irq_lock, flags);

	/*
	 * There is a (rather unlikely) possibility that a vblank interrupt
	 * fired before we set the cfg_done bit. To avoid spuriously
	 * signalling flip completion we need to wait for it to finish.
	 */
	vop2_wait_for_irq_handler(crtc);

	/**
	 * move here is to make sure current fs call function is complete,
	 * so when layer_sel_update is true, we can skip current vblank correctly.
	 */
	vp->layer_sel_update = false;

	spin_lock_irqsave(&crtc->dev->event_lock, flags);
	if (crtc->state->event) {
		WARN_ON(drm_crtc_vblank_get(crtc) != 0);
		WARN_ON(vp->event);

		vp->event = crtc->state->event;
		crtc->state->event = NULL;
	}
	spin_unlock_irqrestore(&crtc->dev->event_lock, flags);

	for_each_old_plane_in_state(old_state, plane, old_pstate, i) {
		if (!old_pstate->fb)
			continue;

		if (old_pstate->fb == plane->state->fb)
			continue;
		if (!vop2->skip_ref_fb)
			drm_framebuffer_get(old_pstate->fb);
		WARN_ON(drm_crtc_vblank_get(crtc) != 0);
		drm_flip_work_queue(&vp->fb_unref_work, old_pstate->fb);
		set_bit(VOP_PENDING_FB_UNREF, &vp->pending);
	}

	vp->pixel_shift.crtc_update_count++;
}

static const struct drm_crtc_helper_funcs vop2_crtc_helper_funcs = {
	.mode_valid = vop2_crtc_mode_valid,
	.mode_fixup = vop2_crtc_mode_fixup,
	.atomic_check = vop2_crtc_atomic_check,
	.atomic_begin = vop2_crtc_atomic_begin,
	.atomic_flush = vop2_crtc_atomic_flush,
	.atomic_enable = vop2_crtc_atomic_enable,
	.atomic_disable = vop2_crtc_atomic_disable,
};

static void vop2_crtc_destroy(struct drm_crtc *crtc)
{
	drm_crtc_cleanup(crtc);
}

static void vop2_crtc_reset(struct drm_crtc *crtc)
{
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(crtc->state);

	if (crtc->state) {
		__drm_atomic_helper_crtc_destroy_state(crtc->state);
		kfree(vcstate);
	}

	vcstate = kzalloc(sizeof(*vcstate), GFP_KERNEL);
	if (!vcstate)
		return;
	crtc->state = &vcstate->base;
	crtc->state->crtc = crtc;

	vcstate->left_margin = 100;
	vcstate->right_margin = 100;
	vcstate->top_margin = 100;
	vcstate->bottom_margin = 100;
	vcstate->background = 0;
}

static struct drm_crtc_state *vop2_crtc_duplicate_state(struct drm_crtc *crtc)
{
	struct rockchip_crtc_state *vcstate;
	struct vop2_video_port *vp = to_vop2_video_port(crtc);

	if (WARN_ON(!crtc->state))
		return NULL;

	vcstate = kmemdup(to_rockchip_crtc_state(crtc->state),
			  sizeof(*vcstate), GFP_KERNEL);
	if (!vcstate)
		return NULL;

	vcstate->vp_id = vp->id;
	if (vcstate->hdr_ext_data)
		drm_property_blob_get(vcstate->hdr_ext_data);
	if (vcstate->acm_lut_data)
		drm_property_blob_get(vcstate->acm_lut_data);
	if (vcstate->post_csc_data)
		drm_property_blob_get(vcstate->post_csc_data);
	if (vcstate->cubic_lut_data)
		drm_property_blob_get(vcstate->cubic_lut_data);
	if (vcstate->post_sharp_data)
		drm_property_blob_get(vcstate->post_sharp_data);
	if (vcstate->dimming_data)
		drm_property_blob_get(vcstate->dimming_data);

	__drm_atomic_helper_crtc_duplicate_state(crtc, &vcstate->base);
	return &vcstate->base;
}

static void vop2_crtc_destroy_state(struct drm_crtc *crtc,
				    struct drm_crtc_state *state)
{
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(state);

	__drm_atomic_helper_crtc_destroy_state(&vcstate->base);
	drm_property_blob_put(vcstate->hdr_ext_data);
	drm_property_blob_put(vcstate->acm_lut_data);
	drm_property_blob_put(vcstate->post_csc_data);
	drm_property_blob_put(vcstate->cubic_lut_data);
	drm_property_blob_put(vcstate->post_sharp_data);
	drm_property_blob_put(vcstate->dimming_data);
	kfree(vcstate);
}

static __maybe_unused struct drm_connector *vop2_get_edp_connector(struct vop2 *vop2)
{
	struct drm_connector *connector;
	struct drm_connector_list_iter conn_iter;

	drm_connector_list_iter_begin(vop2->drm_dev, &conn_iter);
	drm_for_each_connector_iter(connector, &conn_iter) {
		if (connector->connector_type == DRM_MODE_CONNECTOR_eDP) {
			drm_connector_list_iter_end(&conn_iter);
			return connector;
		}
	}
	drm_connector_list_iter_end(&conn_iter);

	return NULL;
}

static int vop2_crtc_set_crc_source(struct drm_crtc *crtc, const char *source_name)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vp->vop2->data;
	const char * const *crc_sources = vop2_data->crc_sources;
	uint8_t crc_sources_num = vop2_data->crc_sources_num;
	const char *src;
	const struct vop2_crc_regs *crc = NULL;
	unsigned long flags;
	struct vop2_win *win;
	int ret = 0;

	/*
	 * Stop path of a region-capable VOP: the started source is latched
	 * in crc_active/crc_source_win, so quiesce from there instead of
	 * re-reading crtc->crc.source — the DRM core clears crc->opened
	 * before calling here, so a concurrent control write may have
	 * replaced (and freed) the string meanwhile.
	 *
	 * crc_active == NULL after a successful open means the encoder
	 * source is active (its CRC runs in the DP controller, not in the
	 * VOP); stop it without touching crc.source either.  Drop the
	 * encoder latch too: this path returns before the common reset
	 * below, and get_crc() must stop skipping entries.
	 */
	if (!source_name && vop2->data->crc_region_nr) {
		if (vp->crc_active) {
			/* crtc/plane source: quiesce the VOP CRC block */
			vop2_crc_disable(vp);
			vop2_crc_set_target(vp, NULL, NULL);
			return 0;
		}
		/*
		 * No VOP block active: stop the encoder source only if it
		 * was actually started.  crtc_crc_release() always calls
		 * set_crc_source(NULL), so this path is reached even when
		 * no source was ever opened — calling analogix_dp_stop_crc()
		 * unconditionally would error on a DP connector whose CRC
		 * was never started.
		 */
		if (!vp->crc_encoder_source)
			return 0;
		spin_lock_irqsave(&vop2->irq_lock, flags);
		vp->crc_encoder_source = false;
		spin_unlock_irqrestore(&vop2->irq_lock, flags);
#ifdef CONFIG_DRM_ANALOGIX_DP
		{
			struct drm_connector *connector;

			connector = vop2_get_edp_connector(vop2);
			if (!connector)
				return -EINVAL;
			return analogix_dp_stop_crc(connector);
		}
#else
		return -ENODEV;
#endif
	}

	/*
	 * Only computed past the stop path above: reading crtc->crc.source
	 * there would race a concurrent control write replacing the string,
	 * contradicting the comment above.
	 */
	src = source_name ?: crtc->crc.source;

	/*
	 * NULL means crc/data was opened before any source was ever written
	 * through crc/control (the DRM core passes crc->source unchanged and
	 * only crc_control_write() ever sets it): nothing to select, reject
	 * instead of dereferencing it in the strcmp() calls below.
	 */
	if (!src)
		return -EINVAL;

	/*
	 * crc_source_win is read by the IRQ handler under irq_lock; the
	 * encoder latch is reset with it for every source switch so a
	 * stale skip never outlives its source.
	 */
	spin_lock_irqsave(&vop2->irq_lock, flags);
	vp->crc_source_win = NULL;
	vp->crc_encoder_source = false;
	spin_unlock_irqrestore(&vop2->irq_lock, flags);

	if (crc_sources && src)
		ret = match_string(crc_sources, crc_sources_num, src);

	/* use crtc crc: global full-screen always on, regions layered per config */
	if (crc_sources && (!strcmp(src, "auto") ||
	    !strcmp(src, "crtc"))) {
		crc = vp->regs->crc;
		if (vop2->data->crc_region_nr && !crc) {
			DRM_DEV_ERROR(vop2->dev, "CRC block not configured\n");
			return -EINVAL;
		}
		if (source_name) {
			if (vop2->data->crc_region_nr) {
				vop2_crc_set_target(vp, crc, NULL);
				vop2_crc_config(vp);
			} else {
				VOP_MODULE_SET(vop2, vp, crc_en, 1);
			}
			ret = 0;
		} else {
			if (vop2->data->crc_region_nr) {
				vop2_crc_disable(vp);
				vop2_crc_set_target(vp, NULL, NULL);
			} else {
				VOP_MODULE_SET(vop2, vp, crc_en, 0);
			}
			ret = 0;
		}
	} else if (!crc_sources || !strcmp(src, "encoder")) {/* use encoder crc */
#ifdef CONFIG_DRM_ANALOGIX_DP
		struct drm_connector *connector;

		connector = vop2_get_edp_connector(vop2);
		if (!connector)
			return -EINVAL;
		/*
		 * "auto" is the vop1-compatible name (the only one on VOPs
		 * without a crc_sources table); "encoder" is the explicit
		 * name on table VOPs, already accepted by
		 * verify_crc_source with values_cnt == 3.
		 */
		if (source_name && (!strcmp(source_name, "auto") ||
				    !strcmp(source_name, "encoder"))) {
			/*
			 * Latch before the (millisecond-scale) AUX
			 * programming: crc->opened is already true, so a
			 * concurrent atomic commit may call get_crc() at any
			 * point from here on.  A latch left set by a failed
			 * start is harmless: the open fails, get_crc()'s
			 * first guard returns early, and the next
			 * set_crc_source() resets it.
			 */
			spin_lock_irqsave(&vop2->irq_lock, flags);
			vp->crc_encoder_source = true;
			spin_unlock_irqrestore(&vop2->irq_lock, flags);
			ret = analogix_dp_start_crc(connector);
		} else if (!source_name) {
			ret = analogix_dp_stop_crc(connector);
		} else {
			ret = -EINVAL;
		}
#else
		return -ENODEV;
#endif
	} else if (crc_sources && ret >= 0) {
		win = vop2_find_win_by_name(vop2, src);
		if (!win)
			return -ENODEV;
		crc = win->crc;
		if (vop2->data->crc_region_nr && !crc) {
			DRM_DEV_ERROR(vop2->dev, "CRC block not configured for %s\n",
				      win->name);
			return -EINVAL;
		}

		if (vop2->data->crc_region_nr) {
			if (source_name) {
				vop2_crc_set_target(vp, crc, win);
				vop2_crc_config(vp);
			} else {
				vop2_crc_disable(vp);
				vop2_crc_set_target(vp, NULL, NULL);
			}
		} else {
			vop2_crc_set_target(vp, NULL, source_name ? win : NULL);
			VOP_WIN_DATA_SET(vop2, win, crc_enable, !!source_name);
		}

		return 0;
	}

	return ret;
}

static int vop2_crtc_verify_crc_source(struct drm_crtc *crtc, const char *source_name,
				       size_t *values_cnt)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	const struct vop2_data *vop2_data = vp->vop2->data;
	const char * const *crc_sources = vop2_data->crc_sources;
	uint8_t crc_sources_num = vop2_data->crc_sources_num;

	if (crc_sources) {
		if (source_name &&
		    match_string(crc_sources, crc_sources_num, source_name) < 0)
			return -EINVAL;
	} else {
		if (source_name && strcmp(source_name, "auto") != 0)
			return -EINVAL;
	}

	/*
	 * Reject sources without a CRC block early: set_crc_source() would
	 * fail on the later crc/data open (-EINVAL), silently stranding any
	 * region/key config accepted through debugfs.  Plane sources need
	 * win->crc; the crtc/auto sources need the CRTC block (vp->regs->crc).
	 *
	 * This function must be free of side effects: crc_control_show
	 * ("cat crc/control") calls it on every table entry, so latching the
	 * target here would leave it pointing at the last entry.  The target
	 * is latched by rockchip_crc_resolve() in the debugfs layer instead,
	 * which snapshots crc->source under crc->lock before calling
	 * resolve_target().
	 */
	if (vop2_data->crc_region_nr) {
		struct vop2_win *win = source_name ?
			vop2_find_win_by_name(vp->vop2, source_name) : NULL;

		if (win && !win->crc)
			return -EINVAL;
		if (!win && source_name && strcmp(source_name, "encoder") != 0 &&
		    !vp->regs->crc)
			return -EINVAL;
	}

	/*
	 * The number of CRC values from encoder is 3 words;
	 * On a region-capable VOP, crtc/plane sources report [global + region0..3]
	 * = 1 + crc_region_nr words (global is always on, regions layered on top);
	 * Other (non region-capable) VOP/CRTC sources report 1 word.
	 */
	if (crc_sources && source_name && strcmp(source_name, "encoder") != 0) {
		*values_cnt = vop2_data->crc_region_nr ?
			      1 + vop2_data->crc_region_nr : 1;
	} else {
		*values_cnt = 3;
	}

	return 0;
}

static const char *const *vop2_crtc_get_crc_sources(struct drm_crtc *crtc, size_t *count)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	const struct vop2_data *vop2_data = vp->vop2->data;

	if (vop2_data->crc_sources) {
		*count = vop2_data->crc_sources_num;
		return vop2_data->crc_sources;
	} else {
		return NULL;
	}
}

static int vop2_crtc_atomic_get_property(struct drm_crtc *crtc,
					 const struct drm_crtc_state *state,
					 struct drm_property *property,
					 uint64_t *val)
{
	struct drm_device *drm_dev = crtc->dev;
	struct rockchip_drm_private *private = drm_dev->dev_private;
	struct drm_mode_config *mode_config = &drm_dev->mode_config;
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(state);
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;

	if (property == mode_config->tv_left_margin_property) {
		*val = vcstate->left_margin;
		return 0;
	}

	if (property == mode_config->tv_right_margin_property) {
		*val = vcstate->right_margin;
		return 0;
	}

	if (property == mode_config->tv_top_margin_property) {
		*val = vcstate->top_margin;
		return 0;
	}

	if (property == mode_config->tv_bottom_margin_property) {
		*val = vcstate->bottom_margin;
		return 0;
	}

	if (property == private->aclk_prop) {
		/* KHZ, keep align with mode->clock */
		*val = clk_get_rate(vop2->aclk) / 1000;
		return 0;
	}

	if (property == private->bg_prop) {
		*val = vcstate->background;
		return 0;
	}

	if (property == private->line_flag_prop) {
		*val = vcstate->line_flag;
		return 0;
	}

	if (property == vp->variable_refresh_rate_prop) {
		*val = vcstate->request_refresh_rate;
		return 0;
	}

	if (property == vp->max_refresh_rate_prop) {
		*val = vcstate->max_refresh_rate;
		return 0;
	}

	if (property == vp->min_refresh_rate_prop) {
		*val = vcstate->min_refresh_rate;
		return 0;
	}

	if (property == vp->reserved_plane_mask_prop) {
		*val = BIT(vp->reserved_plane_phy_id);
		return 0;
	}

	if (property == vp->hdr_ext_data_prop) {
		*val = vcstate->hdr_ext_data ? vcstate->hdr_ext_data->base.id : 0;
		return 0;
	}

	if (property == vp->acm_lut_data_prop) {
		*val = vcstate->acm_lut_data ? vcstate->acm_lut_data->base.id : 0;
		return 0;
	}

	if (property == vp->post_csc_data_prop) {
		*val = vcstate->post_csc_data ? vcstate->post_csc_data->base.id : 0;
		return 0;
	}

	if (property == vp->post_sharp_data_prop) {
		*val = (vcstate->post_sharp_data) ? vcstate->post_sharp_data->base.id : 0;
		return 0;
	}

	if (property == private->cubic_lut_prop) {
		*val = (vcstate->cubic_lut_data) ? vcstate->cubic_lut_data->base.id : 0;
		return 0;
	}

	if (property == private->dimming_data_prop) {
		*val = (vcstate->dimming_data) ? vcstate->dimming_data->base.id : 0;
		return 0;
	}

	if (property == vp->luma_avg_prop) {
		*val = VOP_CTRL_GET(vop2, yavg_frame_out);
		return 0;
	}

	DRM_ERROR("failed to get vop2 crtc property: %s\n", property->name);

	return -EINVAL;
}

static int vop2_crtc_atomic_set_property(struct drm_crtc *crtc,
					 struct drm_crtc_state *state,
					 struct drm_property *property,
					 uint64_t val)
{
	struct drm_device *drm_dev = crtc->dev;
	struct rockchip_drm_private *private = drm_dev->dev_private;
	struct rockchip_crtc_state *vcstate = to_rockchip_crtc_state(state);
	struct drm_mode_config *mode_config = &drm_dev->mode_config;
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	const struct vop2_data *vop2_data = vop2->data;
	bool replaced = false;
	int ret;

	if (property == mode_config->tv_left_margin_property) {
		if (vcstate->sharp_en && val != 100) {
			DRM_ERROR("sharp is enabled, failed to set %s as %llu\n", property->name, val);
			return 0;
		}

		if (vop2_is_left_right_or_odd_even_mode(vcstate) &&
		    vop2->version == VOP_VERSION_RK3576 && val != 100) {
			DRM_ERROR("split is enabled, failed to set %s as %llu\n", property->name, val);
			return 0;
		}
		vcstate->left_margin = val;
		return 0;
	}

	if (property == mode_config->tv_right_margin_property) {
		if (vcstate->sharp_en && val != 100) {
			DRM_ERROR("sharp is enabled, failed to set %s as %llu\n", property->name, val);
			return 0;
		}

		if (vop2_is_left_right_or_odd_even_mode(vcstate) &&
		    vop2->version == VOP_VERSION_RK3576 && val != 100) {
			DRM_ERROR("split is enabled, failed to set %s as %llu\n", property->name, val);
			return 0;
		}
		vcstate->right_margin = val;
		return 0;
	}

	if (property == mode_config->tv_top_margin_property) {
		if (vcstate->sharp_en && val != 100) {
			DRM_ERROR("sharp is enabled, failed to set %s as %llu\n", property->name, val);
			return 0;
		}

		if (vop2_is_left_right_or_odd_even_mode(vcstate) &&
		    vop2->version == VOP_VERSION_RK3576 && val != 100) {
			DRM_ERROR("split is enabled, failed to set %s as %llu\n", property->name, val);
			return 0;
		}
		vcstate->top_margin = val;
		return 0;
	}

	if (property == mode_config->tv_bottom_margin_property) {
		if (vcstate->sharp_en && val != 100) {
			DRM_ERROR("sharp is enabled, failed to set %s as %llu\n", property->name, val);
			return 0;
		}

		if (vop2_is_left_right_or_odd_even_mode(vcstate) &&
		    vop2->version == VOP_VERSION_RK3576 && val != 100) {
			DRM_ERROR("split is enabled, failed to set %s as %llu\n", property->name, val);
			return 0;
		}
		vcstate->bottom_margin = val;
		return 0;
	}

	if (property == private->bg_prop) {
		vcstate->background = val;
		return 0;
	}

	if (property == private->line_flag_prop) {
		vcstate->line_flag = val;
		return 0;
	}

	if (property == vp->variable_refresh_rate_prop) {
		vcstate->request_refresh_rate = val;
		return 0;
	}

	if (property == vp->max_refresh_rate_prop) {
		vcstate->max_refresh_rate = val;
		return 0;
	}

	if (property == vp->min_refresh_rate_prop) {
		vcstate->min_refresh_rate = val;
		return 0;
	}

	if (property == vp->reserved_plane_mask_prop) {
		if (!val || hweight32(val) > 1 || !(val & vop2_data->plane_mask_base))
			vp->reserved_plane_phy_id = ROCKCHIP_VOP2_PHY_ID_INVALID;
		else
			vp->reserved_plane_phy_id = ilog2(val);
		return 0;
	}

	if (property == vp->hdr_ext_data_prop) {
		ret = vop2_atomic_replace_property_blob_from_id(drm_dev,
								&vcstate->hdr_ext_data,
								val,
								-1, -1,
								&replaced);
		return ret;
	}

	if (property == vp->acm_lut_data_prop) {
		ret = vop2_atomic_replace_property_blob_from_id(drm_dev,
								&vcstate->acm_lut_data,
								val,
								sizeof(struct post_acm), -1,
								&replaced);
		return ret;
	}

	if (property == vp->post_csc_data_prop) {
		ret = vop2_atomic_replace_property_blob_from_id(drm_dev,
								&vcstate->post_csc_data,
								val,
								sizeof(struct post_csc), -1,
								&replaced);
		return ret;
	}

	if (property == vp->post_sharp_data_prop) {
		ret = vop2_atomic_replace_property_blob_from_id(drm_dev,
								&vcstate->post_sharp_data,
								val,
								sizeof(struct post_sharp), -1,
								&replaced);
		return ret;
	}

	if (property == private->cubic_lut_prop) {
		ret = vop2_atomic_replace_property_blob_from_id(drm_dev,
								&vcstate->cubic_lut_data,
								val,
								-1, sizeof(struct drm_color_lut),
								&replaced);
		state->color_mgmt_changed |= replaced;
		return ret;
	}

	if (property == private->dimming_data_prop) {
		ret = vop2_atomic_replace_property_blob_from_id(drm_dev,
								&vcstate->dimming_data,
								val,
								-1, -1,
								&replaced);
		vcstate->dimming_changed |= replaced;
		return ret;
	}

	if (property == vp->luma_avg_prop) {
		vop2_luma_avg_control(crtc, !!val);
		return 0;
	}

	DRM_ERROR("failed to set vop2 crtc property %s\n", property->name);

	return -EINVAL;
}

static const struct drm_crtc_funcs vop2_crtc_funcs = {
	.gamma_set = vop2_crtc_legacy_gamma_set,
	.set_config = drm_atomic_helper_set_config,
	.page_flip = drm_atomic_helper_page_flip,
	.destroy = vop2_crtc_destroy,
	.reset = vop2_crtc_reset,
	.atomic_get_property = vop2_crtc_atomic_get_property,
	.atomic_set_property = vop2_crtc_atomic_set_property,
	.atomic_duplicate_state = vop2_crtc_duplicate_state,
	.atomic_destroy_state = vop2_crtc_destroy_state,
	.enable_vblank = vop2_crtc_enable_vblank,
	.disable_vblank = vop2_crtc_disable_vblank,
	.set_crc_source = vop2_crtc_set_crc_source,
	.verify_crc_source = vop2_crtc_verify_crc_source,
	.get_crc_sources = vop2_crtc_get_crc_sources,
	.late_register = vop2_crtc_late_register,
	.early_unregister = vop2_crtc_early_unregister,
};

static void vop2_fb_unref_worker(struct drm_flip_work *work, void *val)
{
	struct vop2_video_port *vp = container_of(work, struct vop2_video_port, fb_unref_work);
	struct drm_framebuffer *fb = val;

	drm_crtc_vblank_put(&vp->rockchip_crtc.crtc);
	if (!vp->vop2->skip_ref_fb)
		drm_framebuffer_put(fb);
}

static void vop2_handle_vblank(struct vop2 *vop2, struct drm_crtc *crtc)
{
	struct drm_device *drm = vop2->drm_dev;
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	unsigned long flags;

	spin_lock_irqsave(&drm->event_lock, flags);
	if (vp->event) {
		drm_crtc_send_vblank_event(crtc, vp->event);
		drm_crtc_vblank_put(crtc);
		vp->event = NULL;
	}
	spin_unlock_irqrestore(&drm->event_lock, flags);

	if (test_and_clear_bit(VOP_PENDING_FB_UNREF, &vp->pending))
		drm_flip_work_commit(&vp->fb_unref_work, system_unbound_wq);
}

static void vop2_handle_vcnt(struct drm_crtc *crtc)
{
	struct drm_device *dev = crtc->dev;
	struct rockchip_drm_private *priv = dev->dev_private;
	struct rockchip_drm_vcnt *vcnt;
	struct drm_pending_vblank_event *e;
	struct timespec64 now;
	unsigned long irqflags;
	int pipe;

	now = ktime_to_timespec64(ktime_get());

	spin_lock_irqsave(&dev->event_lock, irqflags);
	pipe = drm_crtc_index(crtc);
	vcnt = &priv->vcnt[pipe];
	vcnt->sequence++;
	if (vcnt->event) {
		e = vcnt->event;
		e->event.vbl.tv_sec = now.tv_sec;
		e->event.vbl.tv_usec = now.tv_nsec / NSEC_PER_USEC;
		e->event.vbl.sequence = vcnt->sequence;
		drm_send_event_locked(dev, &e->base);
		vcnt->event = NULL;
	}
	spin_unlock_irqrestore(&dev->event_lock, irqflags);
}

static u32 vop2_read_and_clear_active_vp_irqs(struct vop2 *vop2, int vp_id)
{
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data;
	const struct vop_intr *intr;
	int val;

	vp_data = &vop2_data->vp[vp_id];
	intr = vp_data->intr;
	val = VOP_INTR_GET_TYPE(vop2, intr, status, INTR_MASK);
	if (val)
		VOP_INTR_SET_TYPE(vop2, intr, clear, val, 1);
	return val;
}

static void vop2_wb_disable(struct vop2_video_port *vp)
{
	struct vop2 *vop2 = vp->vop2;
	struct vop2_wb *wb = &vop2->wb;

	VOP_MODULE_SET(vop2, wb, enable, 0);
	VOP_CTRL_SET(vop2, wb_dma_finish_and_en, 0);
	vop2_wb_cfg_done(vp);
}

static void vop2_wb_handler(struct vop2_video_port *vp)
{
	struct vop2 *vop2 = vp->vop2;
	struct vop2_wb *wb = &vop2->wb;
	struct vop2_wb_job *job;
	unsigned long flags;
	uint8_t wb_en;
	uint8_t wb_vp_id;
	uint8_t i;
	bool wb_oneframe_mode;

	if (!vop2->wb.regs)
		return;

	wb_oneframe_mode = VOP_MODULE_GET(vop2, wb, one_frame_mode);
	wb_en = VOP_MODULE_GET(vop2, wb, enable);
	wb_vp_id = VOP_MODULE_GET(vop2, wb, vp_id);
	if (wb_vp_id != vp->id)
		return;
	/*
	 * The write back should work in one shot mode,
	 * stop when write back complete in next vsync.
	 */
	if (wb_en && !wb_oneframe_mode)
		vop2_wb_disable(vp);

	spin_lock_irqsave(&wb->job_lock, flags);
	for (i = 0; i < VOP2_WB_JOB_MAX; i++) {
		job = &wb->jobs[i];
		if (job->pending) {
			job->fs_vsync_cnt++;

			if (job->fs_vsync_cnt == 2) {
				job->pending = false;
				job->fs_vsync_cnt = 0;
				drm_writeback_signal_completion(&vop2->wb.conn, 0);
			}
		}
	}
	spin_unlock_irqrestore(&wb->job_lock, flags);
}

static void vop2_dovi_hanle_irqs(struct drm_crtc *crtc, uint32_t active_irqs)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct vop2 *vop2 = vp->vop2;
	struct vop2_dovi_core *dovi_core;
	u32 val = 0;

	if (active_irqs & DOLBY_CORE1_INTR) {
		dovi_core = &vop2->dovi_cores[0];
		val = VOP_MODULE_GET(vop2, dovi_core, interrupt_raw);
		VOP_MODULE_SET(vop2, dovi_core, interrupt_raw, val);
		drm_dbg(vop2, "dovi core1 irq: 0x%x\n", val);
	}

	if (active_irqs & DOLBY_CORE2_INTR) {
		dovi_core = &vop2->dovi_cores[1];
		val = VOP_MODULE_GET(vop2, dovi_core, interrupt_raw);
		VOP_MODULE_SET(vop2, dovi_core, interrupt_raw, val);
		drm_dbg(vop2, "dovi core2 irq: 0x%x\n", val);
	}

	if (active_irqs & DOLBY_CORE3_INTR) {
		dovi_core = &vop2->dovi_cores[2];
		val = VOP_MODULE_GET(vop2, dovi_core, interrupt_raw);
		VOP_MODULE_SET(vop2, dovi_core, interrupt_raw, val);
		drm_dbg(vop2, "dovi core3 irq: 0x%x\n", val);
	}
}

static void vop2_dsc_isr(struct vop2 *vop2)
{
	const struct vop2_data *vop2_data = vop2->data;
	struct vop2_dsc *dsc;
	const struct dsc_error_info *dsc_error_ecw = vop2_data->dsc_error_ecw;
	const struct dsc_error_info *dsc_error_buffer_flow = vop2_data->dsc_error_buffer_flow;
	u32 dsc_error_status = 0, dsc_ecw = 0;
	int i = 0, j = 0;

	for (i = 0; i < vop2_data->nr_dscs; i++) {
		dsc = &vop2->dscs[i];

		if (!dsc->enabled)
			continue;

		dsc_error_status = VOP_MODULE_GET(vop2, dsc, dsc_error_status);
		if (!dsc_error_status)
			continue;
		dsc_ecw = VOP_MODULE_GET(vop2, dsc, dsc_ecw);

		for (j = 0; j < vop2_data->nr_dsc_ecw; j++) {
			if (dsc_ecw == dsc_error_ecw[j].dsc_error_val) {
				DRM_ERROR("dsc%d %s\n", dsc->id, dsc_error_ecw[j].dsc_error_info);
				break;
			}
		}

		if (dsc_ecw == 0x0120ffff) {
			u32 offset = dsc->regs->dsc_status.offset;

			for (j = 0; j < vop2_data->nr_dsc_buffer_flow; j++)
				DRM_ERROR("dsc%d %s:0x%x\n", dsc->id, dsc_error_buffer_flow[j].dsc_error_info,
					  vop2_readl(vop2, offset + (j << 2)));
		}
	}
}

static void vop2_frac_mvrr_update(struct drm_crtc *crtc, struct vop2_video_port *vp)
{
	struct rockchip_crtc_state *vcstate;
	struct drm_display_mode *adjust_mode;
	unsigned int new_vtotal, vfp, new_vfp;

	vcstate = to_rockchip_crtc_state(crtc->state);
	/*
	 * When hdmi qms-vrr is enabled and M_VRR(The difference between
	 * current refresh rate vfp and the vfp of the base fresh rate)
	 * is fractional. Sources should alternate between two sequential
	 * values of M_VRR to better approximate the fractional M_VRR.
	 */
	if (vcstate->hdmi_vrr.next_tfr_val && vcstate->hdmi_vrr.m_const) {
		adjust_mode = &crtc->state->adjusted_mode;
		new_vtotal = rockchip_hdmi_vrr_calc_new_vtotal(vcstate->hdmi_vrr.mconst_val,
							       vcstate->hdmi_vrr.vrr_frame_cnt);
		if (!new_vtotal) {
			DRM_ERROR("qms vrr invalid vtotal\n");
		} else {
			vfp = adjust_mode->vsync_start - adjust_mode->vdisplay;
			new_vfp = vfp + new_vtotal - adjust_mode->vtotal;
			vop2_crtc_update_vrr_timing(crtc, new_vtotal, new_vfp);
			vcstate->hdmi_vrr.vrr_frame_cnt++;
		}
	}
}

static void vop2_vrr_set_vtotal_max(struct vop2_video_port *vp)
{
	struct vop2 *vop2 = vp->vop2;
	struct drm_crtc *crtc = &vp->rockchip_crtc.crtc;
	struct drm_crtc_state *cstate = crtc->state;
	struct rockchip_crtc_state *vcstate;
	struct drm_display_mode *adjust_mode;
	u32 max_vtotal, vtotal, vfp, max_vfp, vrefresh;
	unsigned long flags;
	u8 imd_mode;
	bool in_gap, set_vrr_timing = false;

	if (!cstate)
		return;

	vcstate = to_rockchip_crtc_state(cstate);

	/*
	 * In the current version, only the HDMI interface supports
	 * dynamically changing the frame rate based on the speed at
	 * which userspace commits a new frame (i.e., HDMI_GAMING_VRR).
	 */
	if (!output_if_is_hdmi(vcstate->output_if))
		return;

	adjust_mode = &cstate->adjusted_mode;

	vrefresh = drm_mode_vrefresh(&cstate->adjusted_mode);
	if (!vrefresh || vrefresh < vcstate->min_refresh_rate ||
	    vrefresh > vcstate->max_refresh_rate)
		return;

	max_vtotal = adjust_mode->crtc_vtotal * vrefresh / vcstate->min_refresh_rate;
	vfp = adjust_mode->crtc_vsync_start - adjust_mode->crtc_vdisplay;
	max_vfp = vfp + max_vtotal - adjust_mode->crtc_vtotal;

	spin_lock_irqsave(&vop2->irq_lock, flags);

	/* Only handle GAMING VRR and VRR_OFF */
	if (vcstate->hdmi_vrr.vrr_type != HDMI_GAMING_VRR &&
	    vcstate->hdmi_vrr.vrr_type != HDMI_VRR_OFF)
		goto out;

	/*
	 * emp_frame_gap counts down from VOP2_HDMI_EMP_FRAME_GAP to 0
	 * during VRR enable/disable transitions.  Values outside this
	 * range indicate the transition has completed.
	 */
	in_gap = (vcstate->hdmi_vrr.emp_frame_gap > 0 &&
		  vcstate->hdmi_vrr.emp_frame_gap <= VOP2_HDMI_EMP_FRAME_GAP);

	if (vcstate->hdmi_vrr.vrr_type == HDMI_VRR_OFF) {
		/*
		 * Disabling Gaming VRR: during the gap period, restore
		 * the base refresh rate timing each vsync. After the
		 * gap expires, vop2_crtc_update_vrr() in atomic_flush
		 * will tell HDMI to stop sending EMP packets.
		 */
		if (in_gap) {
			vcstate->hdmi_vrr.emp_frame_gap--;
			vtotal = adjust_mode->crtc_vtotal;
			vfp = adjust_mode->crtc_vsync_start - adjust_mode->crtc_vdisplay;
			imd_mode = 0;
			set_vrr_timing = true;
		}
	} else {
		if (in_gap) {
			/*
			 * Enabling Gaming VRR: wait for the EMP packet gap before
			 * allowing VOP timing changes. EMP was already enabled by
			 * vop2_crtc_update_vrr() in atomic_flush on the first commit.
			 */
			vcstate->hdmi_vrr.emp_frame_gap--;
			if (vcstate->hdmi_vrr.emp_frame_gap == 0)
				vcstate->hdmi_vrr.refresh_rate_ready_to_change = true;
		} else if (vcstate->hdmi_vrr.refresh_rate_ready_to_change &&
			vcstate->min_refresh_rate && vcstate->max_refresh_rate) {
			/* Normal Gaming VRR operation: extend vtotal to max */
			imd_mode = 1;
			vtotal = max_vtotal;
			vfp = max_vfp;
			set_vrr_timing = true;
		}
	}

out:
	spin_unlock_irqrestore(&vop2->irq_lock, flags);

	if (set_vrr_timing) {
		VOP_MODULE_SET(vop2, vp, sw_dsp_vtotal_imd, imd_mode);
		vop2_crtc_update_vrr_timing(crtc, vtotal, vfp);
	}
}

static irqreturn_t vop2_isr(int irq, void *data)
{
	struct vop2 *vop2 = data;
	struct drm_crtc *crtc;
	struct vop2_video_port *vp;
	const struct vop2_data *vop2_data = vop2->data;
	size_t vp_max = min_t(size_t, vop2_data->nr_vps, ROCKCHIP_MAX_CRTC);
	size_t axi_max = min_t(size_t, vop2_data->nr_axi_intr, VOP2_SYS_AXI_BUS_NUM);
	uint32_t vp_irqs[ROCKCHIP_MAX_CRTC];
	uint32_t axi_irqs[VOP2_SYS_AXI_BUS_NUM] = {0};
	uint32_t active_irqs;
	uint32_t wb_irqs;
	int vp_id;
	int pos = 0, remaining, len;
	char vcnt_info[128] = {};
	unsigned long crtc_mask = vop2->active_vp_mask;
	unsigned long flags;
	int ret = IRQ_NONE;
	int i;

#define ERROR_HANDLER(x) \
	do { \
		if (active_irqs & x##_INTR) {\
			DRM_DEV_ERROR_RATELIMITED(vop2->dev, #x " irq err\n"); \
			active_irqs &= ~x##_INTR; \
			ret = IRQ_HANDLED; \
		} \
	} while (0)

	/*
	 * The irq is shared with the iommu. If the runtime-pm state of the
	 * vop2-device is disabled the irq has to be targeted at the iommu.
	 */
	if (!pm_runtime_get_if_in_use(vop2->dev))
		return IRQ_NONE;

	if (vop2_core_clks_enable(vop2)) {
		DRM_DEV_ERROR(vop2->dev, "couldn't enable clocks\n");
		goto out;
	}

	/*
	 * interrupt register has interrupt status, enable and clear bits, we
	 * must hold irq_lock to avoid a race with enable/disable_vblank().
	 */
	spin_lock_irqsave(&vop2->irq_lock, flags);
	for (i = 0; i < vp_max; i++)
		vp_irqs[i] = vop2_read_and_clear_active_vp_irqs(vop2, i);
	for (i = 0; i < axi_max; i++) {
		if (is_used_axi(vop2, i) == false)
			continue;
		axi_irqs[i] = vop2_read_and_clear_axi_irqs(vop2, i);
	}
	wb_irqs = vop2_read_and_clear_wb_irqs(vop2);
	spin_unlock_irqrestore(&vop2->irq_lock, flags);

	for (i = 0; i < vp_max; i++) {
		vp = &vop2->vps[i];
		crtc = &vp->rockchip_crtc.crtc;
		active_irqs = vp_irqs[i];
		if (active_irqs & DSP_HOLD_VALID_INTR) {
			complete(&vp->dsp_hold_completion);
			active_irqs &= ~DSP_HOLD_VALID_INTR;
			ret = IRQ_HANDLED;
		}

		if (active_irqs & LINE_FLAG_INTR) {
			complete(&vp->line_flag_completion);
			active_irqs &= ~LINE_FLAG_INTR;
			ret = IRQ_HANDLED;
		}

		if (active_irqs & LINE_FLAG1_INTR) {
			vop2_handle_vcnt(crtc);
			active_irqs &= ~LINE_FLAG1_INTR;
			ret = IRQ_HANDLED;
		}

		if (vop2->version == VOP_VERSION_RK3528 && vp->id == 1) {
			if (active_irqs & POST_BUF_EMPTY_INTR)
				atomic_inc(&vp->post_buf_empty_flag);

			if (active_irqs & FS_FIELD_INTR &&
			    (atomic_read(&vp->post_buf_empty_flag) > 0 ||
			     vp->need_reset_p2i_flag == true))
				queue_work(vop2->workqueue, &vop2->post_buf_empty_work);
		}

		if (active_irqs & FS_FIELD_INTR) {
			if (vop2->num_sync_vp_masks) {
				pos = scnprintf(vcnt_info, sizeof(vcnt_info),
						"Handle VP%d vsync irq: ", vp->id);
				for_each_set_bit(vp_id, &crtc_mask, ROCKCHIP_MAX_CRTC) {
					remaining = sizeof(vcnt_info) - pos;
					/* reserve 1 byte for '\0' */
					if (remaining <= 1)
						break;

					len = scnprintf(vcnt_info + pos, remaining, "vp%d-vcnt: %d ",
							vp_id, vop2_read_vcnt(&vop2->vps[vp_id]));
					pos += len;
				}
				rockchip_drm_dbg(vop2->dev, VOP_DEBUG_VSYNC, "%s", vcnt_info);
			} else {
				rockchip_drm_dbg(vop2->dev, VOP_DEBUG_VSYNC, "vsync_vp%d", vp->id);
			}
			vop2_wb_handler(vp);
			if (likely(!vp->skip_vsync) || (vp->layer_sel_update == false)) {
				drm_crtc_handle_vblank(crtc);
				vop2_handle_vblank(vop2, crtc);
			}
			vop2_vrr_set_vtotal_max(vp);
			vop2_frac_mvrr_update(crtc, vp);
			active_irqs &= ~FS_FIELD_INTR;
			ret = IRQ_HANDLED;
		}

		if (active_irqs & (DOLBY_CORE1_INTR | DOLBY_CORE2_INTR | DOLBY_CORE3_INTR)) {
			vop2_dovi_hanle_irqs(crtc, active_irqs);
			active_irqs &= ~(DOLBY_CORE1_INTR | DOLBY_CORE2_INTR | DOLBY_CORE3_INTR);
			ret = IRQ_HANDLED;
		}

		if (active_irqs & POST_BUF_EMPTY_INTR) {
			u32 post_buf_empty_line = vop2_read_vcnt(vp);

			vop2_handle_post_buf_empty(crtc);
			DRM_DEV_ERROR_RATELIMITED(vop2->dev, "POST_BUF_EMPTY irq err at vp%u line %u\n",
						  vp->id, post_buf_empty_line);
			active_irqs &= ~POST_BUF_EMPTY_INTR;
			ret = IRQ_HANDLED;
		}

		/* Unhandled irqs are spurious. */
		if (active_irqs)
			DRM_ERROR("Unknown video_port%d IRQs: %02x\n", i, active_irqs);
	}

	if (wb_irqs) {
		active_irqs = wb_irqs;
		ERROR_HANDLER(WB_UV_FIFO_FULL);
		ERROR_HANDLER(WB_YRGB_FIFO_FULL);
	}

	for (i = 0; i < axi_max; i++) {
		if (is_used_axi(vop2, i) == false)
			continue;
		active_irqs = axi_irqs[i];

		ERROR_HANDLER(BUS_ERROR);
		ERROR_HANDLER(MMU_EN);

		/* Unhandled irqs are spurious. */
		if (active_irqs)
			DRM_ERROR("Unknown axi_bus%d IRQs: %02x\n", i, active_irqs);
	}

	if (vop2->data->nr_dscs)
		vop2_dsc_isr(vop2);

	if (vop2_data->crc_region_nr && vop2_crc_irq_handler(vop2) == IRQ_HANDLED)
		ret = IRQ_HANDLED;

	vop2_core_clks_disable(vop2);
out:
	pm_runtime_put(vop2->dev);
	return ret;
}

static void vop3_writeback_complete(struct vop2 *vop2)
{
	struct vop2_wb *wb = &vop2->wb;
	struct vop2_video_port *vp;
	uint8_t wb_vp_id;
	bool wb_oneframe_mode;
	bool wb_en;

	wb_en = VOP_MODULE_GET(vop2, wb, enable);
	wb_oneframe_mode = VOP_MODULE_GET(vop2, wb, one_frame_mode);
	/*
	 * The write back should work in one shot mode,
	 * stop when write back complete in next vsync.
	 */
	if (wb_en && !wb_oneframe_mode) {
		wb_vp_id = VOP_MODULE_GET(vop2, wb, vp_id);
		vp = &vop2->vps[wb_vp_id];
		vop2_wb_disable(vp);
	}
	drm_writeback_signal_completion(&vop2->wb.conn, 0);
}

static irqreturn_t vop3_sys_isr(int irq, void *data)
{
	struct vop2 *vop2 = data;
	const struct vop2_data *vop2_data = vop2->data;
	int ret = IRQ_NONE;
	size_t axi_max = min_t(size_t, vop2_data->nr_axi_intr, VOP2_SYS_AXI_BUS_NUM);
	uint32_t axi_irqs[VOP2_SYS_AXI_BUS_NUM] = {0};
	uint32_t wb_irqs, active_irqs;
	unsigned long flags;
	int i = 0;

	if (vop2->shared_mode_res.shared_mode == ROCKCHIP_VOP2_SHARED_MODE_PRIMARY)
		irq_set_irqchip_state(vop2->virtual_irq, IRQCHIP_STATE_PENDING, true);

#define SYS_ERROR_HANDLER(x) \
	do { \
		if (active_irqs & x##_INTR) {\
			DRM_DEV_ERROR_RATELIMITED(vop2->dev, #x " irq err\n"); \
			active_irqs &= ~x##_INTR; \
			ret = IRQ_HANDLED; \
		} \
	} while (0)

	/*
	 * The irq is shared with the iommu. If the runtime-pm state of the
	 * vop2-device is disabled the irq has to be targeted at the iommu.
	 */
	if (!pm_runtime_get_if_in_use(vop2->dev))
		return IRQ_NONE;

	if (vop2_core_clks_enable(vop2)) {
		DRM_DEV_ERROR(vop2->dev, "couldn't enable clocks\n");
		goto out;
	}

	/*
	 * interrupt register has interrupt status, enable and clear bits, we
	 * must hold irq_lock to avoid a race with enable/disable_vblank().
	 */
	spin_lock_irqsave(&vop2->irq_lock, flags);
	wb_irqs = vop2_read_and_clear_wb_irqs(vop2);
	for (i = 0; i < axi_max; i++) {
		if (is_used_axi(vop2, i) == false)
			continue;
		axi_irqs[i] = vop2_read_and_clear_axi_irqs(vop2, i);
	}
	spin_unlock_irqrestore(&vop2->irq_lock, flags);

	if (wb_irqs) {
		active_irqs = wb_irqs;
		SYS_ERROR_HANDLER(WB_UV_FIFO_FULL);
		SYS_ERROR_HANDLER(WB_YRGB_FIFO_FULL);
		if (active_irqs & WB_COMPLETE_INTR) {
			active_irqs &= ~WB_COMPLETE_INTR;
			vop3_writeback_complete(vop2);
			ret = IRQ_HANDLED;
		}
		/* Unhandled irqs are spurious. */
		if (active_irqs)
			DRM_ERROR("Unknown writeback IRQs: %02x\n", active_irqs);
	}

	for (i = 0; i < axi_max; i++) {
		if (is_used_axi(vop2, i) == false)
			continue;
		active_irqs = axi_irqs[i];

		SYS_ERROR_HANDLER(BUS_ERROR);
		SYS_ERROR_HANDLER(MMU_EN);

		/* Unhandled irqs are spurious. */
		if (active_irqs)
			DRM_ERROR("Unknown axi_bus%d IRQs: %02x\n", i, active_irqs);
	}

	vop2_core_clks_disable(vop2);
out:
	pm_runtime_put(vop2->dev);

	return ret;
}

static irqreturn_t vop3_vp_isr(int irq, void *data)
{
	struct vop2_video_port *vp = data;
	struct vop2 *vop2 = vp->vop2;
	struct drm_crtc *crtc = &vp->rockchip_crtc.crtc;
	uint32_t vp_irqs, active_irqs;
	int ret = IRQ_NONE;
	int vp_id;
	int pos = 0, remaining, len;
	unsigned long flags;
	unsigned long crtc_mask = vop2->active_vp_mask;
	char vcnt_info[128] = {};

	/*
	 * The irq is shared with the iommu. If the runtime-pm state of the
	 * vop2-device is disabled the irq has to be targeted at the iommu.
	 */
	if (!pm_runtime_get_if_in_use(vop2->dev))
		return IRQ_NONE;

	if (vop2_core_clks_enable(vop2)) {
		DRM_DEV_ERROR(vop2->dev, "couldn't enable clocks\n");
		goto out;
	}

	/*
	 * interrupt register has interrupt status, enable and clear bits, we
	 * must hold irq_lock to avoid a race with enable/disable_vblank().
	 */
	spin_lock_irqsave(&vop2->irq_lock, flags);
	vp_irqs = vop2_read_and_clear_active_vp_irqs(vop2, vp->id);
	spin_unlock_irqrestore(&vop2->irq_lock, flags);

	active_irqs = vp_irqs;
	if (active_irqs & DSP_HOLD_VALID_INTR) {
		complete(&vp->dsp_hold_completion);
		active_irqs &= ~DSP_HOLD_VALID_INTR;
		ret = IRQ_HANDLED;
	}

	if (active_irqs & LINE_FLAG_INTR) {
		complete(&vp->line_flag_completion);
		active_irqs &= ~LINE_FLAG_INTR;
		ret = IRQ_HANDLED;
	}

	if (active_irqs & LINE_FLAG1_INTR) {
		vop2_handle_vcnt(crtc);
		active_irqs &= ~LINE_FLAG1_INTR;
		ret = IRQ_HANDLED;
	}

	if (active_irqs & FS_FIELD_INTR) {
		if (vop2->num_sync_vp_masks) {
			pos = scnprintf(vcnt_info, sizeof(vcnt_info), "Handle VP%d vsync irq: ",
					vp->id);
			for_each_set_bit(vp_id, &crtc_mask, ROCKCHIP_MAX_CRTC) {
				remaining = sizeof(vcnt_info) - pos;
				/* reserve 1 byte for '\0' */
				if (remaining <= 1)
					break;

				len = scnprintf(vcnt_info + pos, remaining, "vp%d-vcnt: %d ",
						vp_id, vop2_read_vcnt(&vop2->vps[vp_id]));
				pos += len;
			}
			rockchip_drm_dbg(vop2->dev, VOP_DEBUG_VSYNC, "%s", vcnt_info);
		} else {
			rockchip_drm_dbg(vop2->dev, VOP_DEBUG_VSYNC, "vsync_vp%d", vp->id);
		}
		drm_crtc_handle_vblank(crtc);
		vop2_handle_vblank(vop2, crtc);
		vop2_vrr_set_vtotal_max(vp);
		vop2_frac_mvrr_update(crtc, vp);
		active_irqs &= ~FS_FIELD_INTR;
		ret = IRQ_HANDLED;
	}

	if (active_irqs & POST_BUF_EMPTY_INTR) {
		u32 post_buf_empty_line;

		if (vp->regs->post_buf_empty_dsp_vcnt.mask) {
			post_buf_empty_line = VOP_MODULE_GET(vop2, vp, post_buf_empty_dsp_vcnt);
			VOP_MODULE_SET(vop2, vp, post_buf_empty_dsp_vcnt_clr, 1);
		} else {
			post_buf_empty_line = vop2_read_vcnt(vp);
		}
		DRM_DEV_ERROR_RATELIMITED(vop2->dev, "POST_BUF_EMPTY_INTR irq err at vp%u line %u\n",
					  vp->id, post_buf_empty_line);
		active_irqs &= ~POST_BUF_EMPTY_INTR;
		ret = IRQ_HANDLED;
	}

	/* Unhandled irqs are spurious. */
	if (active_irqs)
		DRM_ERROR("Unknown video_port%d IRQs: %02x\n", vp->id, active_irqs);

	if (vop2_crc_irq_handler_vp(vp) == IRQ_HANDLED)
		ret = IRQ_HANDLED;

	vop2_core_clks_disable(vop2);
out:
	pm_runtime_put(vop2->dev);

	return ret;
}

static int vop2_plane_create_name_property(struct vop2 *vop2, struct vop2_win *win)
{
	struct drm_prop_enum_list *props = vop2->plane_name_list;
	struct drm_property *prop;
	uint64_t bits = BIT_ULL(win->plane_id);

	prop = drm_property_create_bitmask(vop2->drm_dev,
					   DRM_MODE_PROP_IMMUTABLE, "NAME",
					   props, vop2->registered_num_wins,
					   bits);
	if (!prop) {
		DRM_DEV_ERROR(vop2->dev, "create Name prop for %s failed\n", win->name);
		return -ENOMEM;
	}
	win->name_prop = prop;
	drm_object_attach_property(&win->base.base, win->name_prop, bits);

	return 0;
}

static int vop2_plane_create_feature_property(struct vop2 *vop2, struct vop2_win *win)
{
	uint64_t feature = 0;
	struct drm_property *prop;

	static const struct drm_prop_enum_list props[] = {
		{ ROCKCHIP_DRM_PLANE_FEATURE_SCALE, "scale" },
		{ ROCKCHIP_DRM_PLANE_FEATURE_AFBDC, "afbdc" },
	};

	if ((win->max_upscale_factor != 1) || (win->max_downscale_factor != 1))
		feature |= BIT(ROCKCHIP_DRM_PLANE_FEATURE_SCALE);
	if (win->feature & WIN_FEATURE_AFBDC)
		feature |= BIT(ROCKCHIP_DRM_PLANE_FEATURE_AFBDC);

	prop = drm_property_create_bitmask(vop2->drm_dev,
					   DRM_MODE_PROP_IMMUTABLE, "FEATURE",
					   props, ARRAY_SIZE(props),
					   feature);
	if (!prop) {
		DRM_DEV_ERROR(vop2->dev, "create feature prop for %s failed\n", win->name);
		return -ENOMEM;
	}

	win->feature_prop = prop;

	drm_object_attach_property(&win->base.base, win->feature_prop, feature);

	return 0;
}

static int vop2_plane_create_dci_property(struct vop2 *vop2, struct vop2_win *win)
{
	struct drm_property *prop;

	prop = drm_property_create(vop2->drm_dev, DRM_MODE_PROP_BLOB, "DCI_DATA", 0);
	if (!prop) {
		DRM_DEV_ERROR(vop2->dev, "create dci data prop for win%d failed\n",
			      win->win_id);
		return -ENOMEM;
	}
	win->dci_data_prop = prop;
	drm_object_attach_property(&win->base.base, win->dci_data_prop, 0);

	return 0;
}

static int vop2_plane_create_msmart_property(struct vop2 *vop2, struct vop2_win *win)
{
	struct drm_property *prop;

	prop = drm_property_create(vop2->drm_dev, DRM_MODE_PROP_BLOB, "MSMART_DATA", 0);
	if (!prop) {
		DRM_DEV_ERROR(vop2->dev, "create msmart data prop for win%d failed\n",
			      win->win_id);
		return -ENOMEM;
	}
	win->msmart_data_prop = prop;
	drm_object_attach_property(&win->base.base, win->msmart_data_prop, 0);

	return 0;
}

static int vop2_plane_create_cgc_property(struct vop2 *vop2, struct vop2_win *win)
{
	struct drm_property *prop;

	prop = drm_property_create(vop2->drm_dev, DRM_MODE_PROP_BLOB, "EXT_DATA", 0);
	if (!prop) {
		DRM_DEV_ERROR(vop2->dev, "create cgc data prop for win%d failed\n",
			      win->win_id);
		return -ENOMEM;
	}
	win->rk_plane_extend_data_prop = prop;
	drm_object_attach_property(&win->base.base, win->rk_plane_extend_data_prop, 0);

	return 0;
}

static bool vop3_ignore_plane(struct vop2 *vop2, struct vop2_win *win)
{
	switch (vop2->version) {
	case VOP_VERSION_RK3528:
	case VOP_VERSION_RK3562:
	case VOP_VERSION_RK3576:
		if (vop2->esmart_lb_mode == VOP3_ESMART_8K_MODE &&
		    win->phys_id != ROCKCHIP_VOP2_ESMART0)
			return true;
		else if (vop2->esmart_lb_mode == VOP3_ESMART_4K_4K_MODE &&
			 (win->phys_id == ROCKCHIP_VOP2_ESMART1 ||
			  win->phys_id == ROCKCHIP_VOP2_ESMART3))
			return true;
		else if (vop2->esmart_lb_mode == VOP3_ESMART_4K_2K_2K_MODE &&
			 win->phys_id == ROCKCHIP_VOP2_ESMART1)
			return true;
		else if (vop2->esmart_lb_mode == VOP3_ESMART_4K_4K_4K_MODE &&
			 win->phys_id == ROCKCHIP_VOP2_ESMART3)
			return true;
		else
			return false;
	case VOP_VERSION_RK3538:
		if (vop2->esmart_lb_mode == VOP3_ESMART_4K_4K_MODE &&
		    win->phys_id == ROCKCHIP_VOP2_ESMART2)
			return true;
		else
			return false;
	case VOP_VERSION_RK3568:
	case VOP_VERSION_RK3572:
	case VOP_VERSION_RK3588:
	default:
		return false;
	}
}

static int vop2_get_max_output_width(struct vop2 *vop2, struct vop2_win *win)
{
	int width = vop2->data->win[win->win_id].max_output.width;

	if (vop2_cluster_window(win))
		return width;

	switch (vop2->version) {
	case VOP_VERSION_RK3528:
	case VOP_VERSION_RK3562:
		if (vop2->esmart_lb_mode == VOP3_ESMART_2K_2K_2K_2K_MODE)
			return width / 2;
		else if (vop2->esmart_lb_mode == VOP3_ESMART_4K_2K_2K_MODE &&
			 (win->phys_id == ROCKCHIP_VOP2_ESMART2 ||
			  win->phys_id == ROCKCHIP_VOP2_ESMART3))
			return width / 2;
		else
			return width;
	case VOP_VERSION_RK3538:
		if (vop2->esmart_lb_mode == VOP3_ESMART_4K_2K_2K_MODE &&
		    win->phys_id == ROCKCHIP_VOP2_ESMART1)
			return width / 2;
		else
			return width;
	case VOP_VERSION_RK3576:
		if (vop2->esmart_lb_mode == VOP3_ESMART_4K_4K_2K_2K_MODE &&
		    (win->phys_id == ROCKCHIP_VOP2_ESMART2 ||
		     win->phys_id == ROCKCHIP_VOP2_ESMART3))
			return width / 2;
		else
			return width;
	case VOP_VERSION_RK3568:
	case VOP_VERSION_RK3572:
	case VOP_VERSION_RK3588:
	default:
		return width;
	}
}

static int rk3576_shared_mode_esmart_scale_engine(int phy_id)
{
	switch (phy_id) {
	case ROCKCHIP_VOP2_ESMART0:
		return 0;
	case ROCKCHIP_VOP2_ESMART1:
		return 1;
	case ROCKCHIP_VOP2_ESMART2:
		return 2;
	case ROCKCHIP_VOP2_ESMART3:
		return 3;
	default:
		DRM_ERROR("Unsupported phy_id:%d\n", phy_id);
		return 0;
	}
}

static int vop3_get_esmart_scale_engine_by_lb_mode(struct vop2 *vop2, int phy_id)
{
	const struct vop2_scale_engine *scale_engine = vop2->data->scale_engine;
	int i;

	/* Find the scale engine configurations according to the esmart lb mode */
	scale_engine += vop2->esmart_lb_mode * VOP2_MAX_MULTI_AREA_WIN;

	for (i = 0; i < VOP2_MAX_MULTI_AREA_WIN; i++) {
		if (scale_engine[i].plane_phy_id == phy_id)
			return scale_engine[i].scale_engine_num;
	}

	return 0;
}

/**
 * RK3528/RK3562/RK3576 platforms require configuring the scale engine number
 * for each esmart window during driver initialization. The configuration
 * follows these rules:
 *
 * 1. The scale engine number must be unique for each esmart window.
 * 2. Valid scale engine numbers are determined by the esmart lb mode:
 *    - VOP3_ESMART_8K_MODE supports 0
 *    - VOP3_ESMART_4K_4K_MODE supports 0, 1
 *    - VOP3_ESMART_4K_2K_2K_MODE supports 0, 1, 2
 *    - VOP3_ESMART_2K_2K_2K_2K_MODE supports 0, 1, 2, 3
 *    - VOP3_ESMART_4K_4K_4K_MODE supports 0, 1, 2
 *    - VOP3_ESMART_4K_4K_2K_2K_MODE supports 0, 1, 2, 3
 * 3. Scale engine number is static and fixed at init time, cannot be changed
 *    dynamically.
 */
static void vop3_init_esmart_scale_engine(struct vop2 *vop2)
{
	struct drm_plane *plane = NULL;

	if (!vop2->data->scale_engine)
		return;

	drm_for_each_plane(plane, vop2->drm_dev) {
		struct vop2_win *win = to_vop2_win(plane);

		if (win->parent || !vop2_multi_area_window(win))
			continue;

		if (vop2->shared_mode_res.shared_mode)
			win->scale_engine_num = rk3576_shared_mode_esmart_scale_engine(win->phys_id);
		else
			win->scale_engine_num = vop3_get_esmart_scale_engine_by_lb_mode(vop2, win->phys_id);
	}
}

static int vop2_plane_init(struct vop2 *vop2, struct vop2_win *win, unsigned long possible_crtcs)
{
	struct rockchip_drm_private *private = vop2->drm_dev->dev_private;
	unsigned int blend_caps = BIT(DRM_MODE_BLEND_PIXEL_NONE) | BIT(DRM_MODE_BLEND_PREMULTI) |
				  BIT(DRM_MODE_BLEND_COVERAGE);
	unsigned int max_width, max_height;
	const uint64_t *format_modifiers;
	int ret;

	/*
	 * Some userspace software don't want use afbc plane
	 */
	if (win->feature & WIN_FEATURE_AFBDC) {
		if (vop2->disable_afbc_win)
			return -EACCES;
	}

	/*
	 * Some userspace software don't want cluster sub plane
	 */
	if (!vop2->support_multi_area) {
		if (win->feature & WIN_FEATURE_CLUSTER_SUB)
			return -EACCES;
	}

	/* ignore some plane register according vop3 esmart lb mode */
	if (vop3_ignore_plane(vop2, win))
		return -EACCES;

	if (vop2->disable_afbc_mask & BIT(win->phys_id)) {
		format_modifiers = NULL;
		win->feature &= ~WIN_FEATURE_AFBDC;
	} else {
		format_modifiers = win->format_modifiers;
	}
	ret = drm_universal_plane_init(vop2->drm_dev, &win->base, possible_crtcs,
				       &vop2_plane_funcs, win->formats, win->nformats,
				       format_modifiers, win->type, win->name);
	if (ret) {
		DRM_DEV_ERROR(vop2->dev, "failed to initialize plane %d\n", ret);
		return ret;
	}

	drm_plane_helper_add(&win->base, &vop2_plane_helper_funcs);

	drm_object_attach_property(&win->base.base, private->eotf_prop, 0);
	drm_plane_create_color_properties(&win->base,
					  BIT(DRM_COLOR_YCBCR_BT601) |
					  BIT(DRM_COLOR_YCBCR_BT709) |
					  BIT(DRM_COLOR_YCBCR_BT2020),
					  BIT(DRM_COLOR_YCBCR_LIMITED_RANGE) |
					  BIT(DRM_COLOR_YCBCR_FULL_RANGE),
					  DRM_COLOR_YCBCR_BT601,
					  DRM_COLOR_YCBCR_LIMITED_RANGE);
	if (win->regs->background.mask && !win->parent && !vop2_cluster_window(win))
		drm_object_attach_property(&win->base.base, private->bg_prop, 0);

	drm_object_attach_property(&win->base.base, private->async_commit_prop, 0);

	if (win->parent)
		drm_object_attach_property(&win->base.base, private->share_id_prop,
					   win->parent->base.base.id);
	else
		drm_object_attach_property(&win->base.base, private->share_id_prop,
					   win->base.base.id);

	drm_object_attach_property(&win->base.base, private->dovi_input_type_prop, 0);

	if (win->supported_rotations)
		drm_plane_create_rotation_property(&win->base, DRM_MODE_ROTATE_0,
						   DRM_MODE_ROTATE_0 | win->supported_rotations);
	drm_plane_create_alpha_property(&win->base);
	drm_plane_create_blend_mode_property(&win->base, blend_caps);
	drm_plane_create_zpos_property(&win->base, win->win_id, 0, vop2->registered_num_wins - 1);
	/*
	 * Skip scaling filter property on:
	 * 1. windows without scaling capability
	 * 2. esmart sub-windows
	 * 3. cluster windows on RK3568/RK3588 (hardware doesn't support NEAREST_NEIGHBOR filter)
	 */
	if (win->regs->scl && !vop2_multi_area_sub_window(win) &&
	    (!vop2_cluster_window(win) || is_vop3(vop2)))
		drm_plane_create_scaling_filter_property(&win->base,
							 BIT(DRM_SCALING_FILTER_DEFAULT) |
							 BIT(DRM_SCALING_FILTER_NEAREST_NEIGHBOR));
	vop2_plane_create_name_property(vop2, win);
	vop2_plane_create_feature_property(vop2, win);
	if (win->feature & WIN_FEATURE_DCI)
		vop2_plane_create_dci_property(vop2, win);
	if (win->feature & WIN_FEATURE_MSMART)
		vop2_plane_create_msmart_property(vop2, win);
	if (!win->parent && win->feature & WIN_FEATURE_CGC)
		vop2_plane_create_cgc_property(vop2, win);

	max_width = vop2->data->win[win->win_id].max_input.width;
	max_height = vop2->data->win[win->win_id].max_input.height;
	win->input_width_prop = drm_property_create_range(vop2->drm_dev, DRM_MODE_PROP_IMMUTABLE,
							  "INPUT_WIDTH", 0, max_width);
	win->input_height_prop = drm_property_create_range(vop2->drm_dev, DRM_MODE_PROP_IMMUTABLE,
							   "INPUT_HEIGHT", 0, max_height);

	max_width = vop2_get_max_output_width(vop2, win);
	max_height = vop2->data->win[win->win_id].max_output.height;
	win->output_width_prop = drm_property_create_range(vop2->drm_dev, DRM_MODE_PROP_IMMUTABLE,
							   "OUTPUT_WIDTH", 0, max_width);
	win->output_height_prop = drm_property_create_range(vop2->drm_dev, DRM_MODE_PROP_IMMUTABLE,
							    "OUTPUT_HEIGHT", 0, max_height);
	win->scale_prop = drm_property_create_range(vop2->drm_dev, DRM_MODE_PROP_IMMUTABLE,
						    "SCALE_RATE", win->max_downscale_factor,
						    win->max_upscale_factor);
	/*
	 * Support 24 bit(RGB888) or 16 bit(rgb565) color key.
	 * Bit 31 is used as a flag to disable (0) or enable
	 * color keying (1).
	 */
	win->color_key_prop = drm_property_create_range(vop2->drm_dev, 0, "colorkey", 0,
							0x80ffffff);

	if (!win->input_width_prop || !win->input_height_prop ||
	    !win->output_width_prop || !win->output_height_prop ||
	    !win->scale_prop || !win->color_key_prop) {
		DRM_ERROR("failed to create property\n");
		return -ENOMEM;
	}

	drm_object_attach_property(&win->base.base, win->input_width_prop, 0);
	drm_object_attach_property(&win->base.base, win->input_height_prop, 0);
	drm_object_attach_property(&win->base.base, win->output_width_prop, 0);
	drm_object_attach_property(&win->base.base, win->output_height_prop, 0);
	drm_object_attach_property(&win->base.base, win->scale_prop, 0);
	if (win->regs->color_key.mask)
		drm_object_attach_property(&win->base.base, win->color_key_prop, 0);

	/*
	 * argb1555 support alpha map config from userspace:
	 * bit[7, 0]: alpha 0 mapping value;
	 * bit[15,8]: alpha 1 mapping value;
	 * bit[31]  : alpha map enable.
	 */
	if (vop2_supported_argb1555(vop2, win) && !win->parent) {
		win->alpha_map_prop = drm_property_create_range(vop2->drm_dev, 0, "alpha_map", 0,
								0x8fffffff);
		if (!win->alpha_map_prop) {
			DRM_ERROR("failed to create alpha_map property\n");
			return -ENOMEM;
		}

		drm_object_attach_property(&win->base.base, win->alpha_map_prop, 0x8000ff00);
	}

	return 0;
}

static u8 vop2_win_get_possible_crtcs(struct vop2 *vop2, struct vop2_win *win, u8 enabled_vp_mask)
{
	u8 enable_vp_nr = hweight8(enabled_vp_mask);
	u8 possible_crtcs = 0;
	u8 vp_mask = 0;
	int i;

	for (i = 0; i < enable_vp_nr; i++) {
		vp_mask = ffs(enabled_vp_mask) - 1;
		if (win->possible_vp_mask & BIT(vp_mask))
			possible_crtcs |= BIT(i);
		enabled_vp_mask &= ~BIT(vp_mask);
	}

	if (!possible_crtcs)
		DRM_WARN("%s(possible_vp_mask = 0x%08x) has no possible crtcs\n",
			 win->name, win->possible_vp_mask);

	return possible_crtcs;
}

static struct drm_plane *vop2_cursor_plane_init(struct vop2_video_port *vp, u8 enabled_vp_mask,
						u32 registered_num_crtcs)
{
	struct vop2 *vop2 = vp->vop2;
	struct drm_plane *cursor = NULL;
	struct vop2_win *win;
	u32 possible_crtcs;

	win = vop2_find_win_by_phys_id(vop2, vp->cursor_win_id);
	if (win) {
		if (!vop2_win_can_attach_to_vp(vp, win)) {
			DRM_DEV_ERROR(vop2->dev,
				      "Assigned cursor plane: %s can not attach to VP%d\n",
				      vop2_plane_phys_id_to_string(vp->cursor_win_id), vp->id);
			return NULL;
		}

		if (vop2->disable_win_move)
			possible_crtcs = BIT(registered_num_crtcs);
		else
			possible_crtcs = vop2_win_get_possible_crtcs(vop2, win, enabled_vp_mask);
		win->type = DRM_PLANE_TYPE_CURSOR;
		win->zpos = vop2->registered_num_wins - 1;
		if (!vop2_plane_init(vop2, win, possible_crtcs))
			cursor = &win->base;
	}

	return cursor;
}

static int vop2_gamma_init(struct vop2 *vop2)
{
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data;
	struct vop2_video_port *vp;
	struct device *dev = vop2->dev;
	u16 *r_base, *g_base, *b_base;
	struct drm_crtc *crtc;
	int i = 0, j = 0;
	u32 lut_len = 0;

	if (!vop2->lut_res.regs)
		return 0;

	for (i = 0; i < vop2_data->nr_vps; i++) {
		if (vop2_skip_shared_vp(vop2, i))
			continue;
		vp = &vop2->vps[i];
		crtc = &vp->rockchip_crtc.crtc;
		if (!crtc->dev)
			continue;
		vp_data = &vop2_data->vp[vp->id];
		lut_len = vp_data->gamma_lut_len;
		if (!lut_len)
			continue;
		if (!vp->gamma_lut_active) {
			vp->lut = devm_kmalloc_array(dev, lut_len, sizeof(*vp->lut), GFP_KERNEL);
			if (!vp->lut)
				return -ENOMEM;

			for (j = 0; j < lut_len; j++) {
				u32 b = j * lut_len * lut_len;
				u32 g = j * lut_len;
				u32 r = j;

				vp->lut[j] = r | g | b;
			}
		}

		drm_mode_crtc_set_gamma_size(crtc, lut_len);
		drm_crtc_enable_color_mgmt(crtc, 0, false, lut_len);
		r_base = crtc->gamma_store;
		g_base = r_base + crtc->gamma_size;
		b_base = g_base + crtc->gamma_size;
		for (j = 0; j < lut_len; j++) {
			rockchip_vop2_crtc_fb_gamma_get(crtc, &r_base[j],
							&g_base[j],
							&b_base[j], j);
		}
	}

	return 0;
}

static int vop2_crtc_create_reserved_plane_mask_property(struct vop2 *vop2,
							 struct drm_crtc *crtc)
{
	struct drm_property *prop;
	struct vop2_video_port *vp = to_vop2_video_port(crtc);

	static const struct drm_prop_enum_list props[] = {
		{ ROCKCHIP_VOP2_CLUSTER0, "Cluster0" },
		{ ROCKCHIP_VOP2_CLUSTER1, "Cluster1" },
		{ ROCKCHIP_VOP2_ESMART0, "Esmart0" },
		{ ROCKCHIP_VOP2_ESMART1, "Esmart1" },
		{ ROCKCHIP_VOP2_SMART0, "Smart0" },
		{ ROCKCHIP_VOP2_SMART1, "Smart1" },
		{ ROCKCHIP_VOP2_CLUSTER2, "Cluster2" },
		{ ROCKCHIP_VOP2_CLUSTER3, "Cluster3" },
		{ ROCKCHIP_VOP2_ESMART2, "Esmart2" },
		{ ROCKCHIP_VOP2_ESMART3, "Esmart3" },
	};

	prop = drm_property_create_bitmask(vop2->drm_dev, 0, "RESERVED_PLANE_MASK",
					   props, ARRAY_SIZE(props), 0xffffffff);
	if (!prop) {
		DRM_DEV_ERROR(vop2->dev, "create reserved_plane_mask prop for vp%d failed\n", vp->id);
		return -ENOMEM;
	}

	vp->reserved_plane_mask_prop = prop;
	drm_object_attach_property(&crtc->base, vp->reserved_plane_mask_prop, BIT(vp->reserved_plane_phy_id));

	return 0;
}

static int vop2_crtc_create_plane_mask_property(struct vop2 *vop2,
						struct drm_crtc *crtc,
						uint32_t plane_mask)
{
	struct drm_property *prop;
	struct vop2_video_port *vp = to_vop2_video_port(crtc);

	static const struct drm_prop_enum_list props[] = {
		{ ROCKCHIP_VOP2_CLUSTER0, "Cluster0" },
		{ ROCKCHIP_VOP2_CLUSTER1, "Cluster1" },
		{ ROCKCHIP_VOP2_ESMART0, "Esmart0" },
		{ ROCKCHIP_VOP2_ESMART1, "Esmart1" },
		{ ROCKCHIP_VOP2_SMART0, "Smart0" },
		{ ROCKCHIP_VOP2_SMART1, "Smart1" },
		{ ROCKCHIP_VOP2_CLUSTER2, "Cluster2" },
		{ ROCKCHIP_VOP2_CLUSTER3, "Cluster3" },
		{ ROCKCHIP_VOP2_ESMART2, "Esmart2" },
		{ ROCKCHIP_VOP2_ESMART3, "Esmart3" },
		{ ROCKCHIP_VOP2_CURSOR0, "Cursor0" },
		{ ROCKCHIP_VOP2_CURSOR1, "Cursor1" },
	};

	prop = drm_property_create_bitmask(vop2->drm_dev,
					   DRM_MODE_PROP_IMMUTABLE, "PLANE_MASK",
					   props, ARRAY_SIZE(props),
					   0xffffffff);
	if (!prop) {
		DRM_DEV_ERROR(vop2->dev, "create plane_mask prop for vp%d failed\n", vp->id);
		return -ENOMEM;
	}

	vp->plane_mask_prop = prop;
	drm_object_attach_property(&crtc->base, vp->plane_mask_prop, plane_mask);

	return 0;
}

static int vop2_crtc_create_feature_property(struct vop2 *vop2, struct drm_crtc *crtc)
{
	const struct vop2_data *vop2_data = vop2->data;
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp->id];
	struct drm_property *prop;
	u64 feature = 0;

	static const struct drm_prop_enum_list props[] = {
		{ ROCKCHIP_DRM_CRTC_FEATURE_ALPHA_SCALE, "ALPHA_SCALE" },
		{ ROCKCHIP_DRM_CRTC_FEATURE_HDR10, "HDR10" },
		{ ROCKCHIP_DRM_CRTC_FEATURE_DOVI, "DOVI" },
		{ ROCKCHIP_DRM_CRTC_FEATURE_VIVID_HDR, "VIVID_HDR" },
	};

	if (vp_data->feature & VOP_FEATURE_ALPHA_SCALE)
		feature |= BIT(ROCKCHIP_DRM_CRTC_FEATURE_ALPHA_SCALE);
	if (vp_data->feature & VOP_FEATURE_HDR10)
		feature |= BIT(ROCKCHIP_DRM_CRTC_FEATURE_HDR10);
	if (vp_data->feature & VOP_FEATURE_DOVI)
		feature |= BIT(ROCKCHIP_DRM_CRTC_FEATURE_DOVI);
	if (vp_data->feature & VOP_FEATURE_VIVID_HDR)
		feature |= BIT(ROCKCHIP_DRM_CRTC_FEATURE_VIVID_HDR);

	prop = drm_property_create_bitmask(vop2->drm_dev,
					   DRM_MODE_PROP_IMMUTABLE, "FEATURE",
					   props, ARRAY_SIZE(props),
					   0xffffffff);
	if (!prop) {
		DRM_DEV_ERROR(vop2->dev, "create FEATURE prop for vp%d failed\n", vp->id);
		return -ENOMEM;
	}

	vp->feature_prop = prop;
	drm_object_attach_property(&crtc->base, vp->feature_prop, feature);

	prop = drm_property_create_range(vop2->drm_dev, DRM_MODE_PROP_IMMUTABLE, "OUTPUT_WIDTH",
					 0, vop2->data->vp[vp->id].max_output.width);
	if (!prop) {
		DRM_DEV_ERROR(vop2->dev, "create OUTPUT_WIDTH prop for vp%d failed\n", vp->id);
		return -ENOMEM;
	}
	vp->output_width_prop = prop;
	drm_object_attach_property(&crtc->base, vp->output_width_prop, 0);

	prop = drm_property_create_range(vop2->drm_dev, DRM_MODE_PROP_IMMUTABLE, "OUTPUT_DCLK",
					 0, vop2->data->vp[vp->id].dclk_max);
	if (!prop) {
		DRM_DEV_ERROR(vop2->dev, "create OUTPUT_DCLK prop for vp%d failed\n", vp->id);
		return -ENOMEM;
	}
	vp->output_dclk_prop = prop;
	drm_object_attach_property(&crtc->base, vp->output_dclk_prop, 0);

	if (vop2->data->ctrl->yavg_en.mask) {
		prop = drm_property_create_range(vop2->drm_dev, 0, "LUMA_AVG",
						 0, 255);
		if (!prop) {
			DRM_DEV_ERROR(vop2->dev, "create LUMA_AVG prop for vp%d failed\n", vp->id);
			return -ENOMEM;
		}
		vp->luma_avg_prop = prop;
		drm_object_attach_property(&crtc->base, vp->luma_avg_prop, 0);
	}

	return 0;
}

static int vop2_crtc_create_vrr_property(struct vop2 *vop2, struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct drm_property *prop;

	prop = drm_property_create_range(vop2->drm_dev, 0, "variable refresh rate", 0, 144);
	if (!prop) {
		DRM_DEV_ERROR(vop2->dev, "create vrr prop for vp%d failed\n", vp->id);
		return -ENOMEM;
	}
	vp->variable_refresh_rate_prop = prop;
	drm_object_attach_property(&crtc->base, vp->variable_refresh_rate_prop, 0);

	prop = drm_property_create_range(vop2->drm_dev, 0, "max refresh rate", 0, 144);
	if (!prop) {
		DRM_DEV_ERROR(vop2->dev, "create vrr prop for vp%d failed\n", vp->id);
		return -ENOMEM;
	}
	vp->max_refresh_rate_prop = prop;
	drm_object_attach_property(&crtc->base, vp->max_refresh_rate_prop, 0);

	prop = drm_property_create_range(vop2->drm_dev, 0, "min refresh rate", 0, 144);
	if (!prop) {
		DRM_DEV_ERROR(vop2->dev, "create vrr prop for vp%d failed\n", vp->id);
		return -ENOMEM;
	}
	vp->min_refresh_rate_prop = prop;
	drm_object_attach_property(&crtc->base, vp->min_refresh_rate_prop, 0);

	return 0;
}

static int vop2_crtc_create_hdr_property(struct vop2 *vop2, struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct drm_property *prop;

	prop = drm_property_create(vop2->drm_dev, DRM_MODE_PROP_BLOB, "HDR_EXT_DATA", 0);
	if (!prop) {
		DRM_DEV_ERROR(vop2->dev, "create hdr ext data prop for vp%d failed\n", vp->id);
		return -ENOMEM;
	}
	vp->hdr_ext_data_prop = prop;
	drm_object_attach_property(&crtc->base, vp->hdr_ext_data_prop, 0);

	return 0;
}

static int vop2_crtc_create_post_acm_property(struct vop2 *vop2, struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct drm_property *prop;

	prop = drm_property_create(vop2->drm_dev, DRM_MODE_PROP_BLOB, "ACM_LUT_DATA", 0);
	if (!prop) {
		DRM_DEV_ERROR(vop2->dev, "create acm lut data prop for vp%d failed\n", vp->id);
		return -ENOMEM;
	}
	vp->acm_lut_data_prop = prop;
	drm_object_attach_property(&crtc->base, vp->acm_lut_data_prop, 0);

	return 0;
}

static int vop2_crtc_create_post_csc_property(struct vop2 *vop2, struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct drm_property *prop;

	prop = drm_property_create(vop2->drm_dev, DRM_MODE_PROP_BLOB, "POST_CSC_DATA", 0);
	if (!prop) {
		DRM_DEV_ERROR(vop2->dev, "create post csc data prop for vp%d failed\n", vp->id);
		return -ENOMEM;
	}
	vp->post_csc_data_prop = prop;
	drm_object_attach_property(&crtc->base, vp->post_csc_data_prop, 0);

	return 0;
}

static int vop2_crtc_create_post_sharp_property(struct vop2 *vop2, struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);
	struct drm_property *prop;

	prop = drm_property_create(vop2->drm_dev, DRM_MODE_PROP_BLOB, "POST_SHARP_DATA", 0);
	if (!prop) {
		DRM_DEV_ERROR(vop2->dev, "create post sharp data prop for vp%d failed\n", vp->id);
		return -ENOMEM;
	}
	vp->post_sharp_data_prop = prop;
	drm_object_attach_property(&crtc->base, vp->post_sharp_data_prop, 0);

	return 0;
}
#define RK3566_MIRROR_PLANE_MASK (BIT(ROCKCHIP_VOP2_CLUSTER1) | BIT(ROCKCHIP_VOP2_ESMART1) | \
				  BIT(ROCKCHIP_VOP2_SMART1))

/*
 * Returns:
 * Registered crtc number on success, negative error code on failure.
 */
static int vop2_create_crtc(struct vop2 *vop2, uint8_t enabled_vp_mask)
{
	const struct vop2_data *vop2_data = vop2->data;
	struct drm_device *drm_dev = vop2->drm_dev;
	struct device *dev = vop2->dev;
	struct drm_plane *primary;
	struct drm_plane *cursor = NULL;
	struct drm_crtc *crtc;
	struct device_node *port;
	struct vop2_win *win = NULL;
	struct vop2_video_port *vp;
	const struct vop2_video_port_data *vp_data;
	uint32_t possible_crtcs;
	uint64_t soc_id;
	uint32_t registered_num_crtcs = 0;
	uint32_t plane_mask = 0;
	char clk_name[16];
	int i = 0, j = 0, k = 0;
	int ret = 0;
	int overlay_plane_index = 0;
	bool be_used_for_primary_plane = false;
	bool find_primary_plane = false;
	bool bootloader_initialized = false;
	struct rockchip_drm_private *private = drm_dev->dev_private;

	/*
	 * We set plane_mask from dts or bootloader
	 * if all the plane_mask are zero, that means
	 * the bootloader don't initialized the vop, or
	 * something is wrong, the kernel will try to
	 * initial all the vp.
	 */
	for (i = 0; i < vop2_data->nr_vps; i++) {
		if (vop2_skip_shared_vp(vop2, i))
			continue;
		vp = &vop2->vps[i];
		if (vp->plane_mask) {
			bootloader_initialized = true;
			break;
		}
	}

	/*
	 * Create primary plane for eache crtc first, since we need
	 * to pass them to drm_crtc_init_with_planes, which sets the
	 * "possible_crtcs" to the newly initialized crtc.
	 */
	for (i = 0; i < vop2_data->nr_vps; i++) {
		vp_data = &vop2_data->vp[i];
		vp = &vop2->vps[i];
		vp->vop2 = vop2;
		vp->id = vp_data->id;
		vp->regs = vp_data->regs;
		vp->lut_dma_rid = vp_data->lut_dma_rid;
		vp->cursor_win_id = -1;
		vp->dclk_max = vp_data->dclk_max;
		vp->max_output = vp_data->max_output;
		if (cpu_is_rk3538()) { /* RK3538 max support 1920x1080P60 */
			vp->dclk_max = 148500000;
			vp->max_output.width = 1920;
		}
		primary = NULL;
		cursor = NULL;

		if (vop2_skip_shared_vp(vop2, i))
			continue;
		/*
		 * make sure that the vp to be registered has at least one connector.
		 */
		if (!(enabled_vp_mask & BIT(vp->id))) {
			vop2->vps[vp->id].primary_plane_phy_id = ROCKCHIP_VOP2_PHY_ID_INVALID;
			continue;
		}

		/*
		 * we assume a vp with a zero plane_mask(set from dts or bootloader)
		 * as unused.
		 */
		if (!vp->plane_mask && bootloader_initialized) {
			DRM_DEV_INFO(vop2->dev, "VP%d plane_mask is zero, so ignore register crtc\n", vp->id);
			continue;
		}

		if (vop2_soc_is_rk3566())
			soc_id = vp_data->soc_id[1];
		else
			soc_id = vp_data->soc_id[0];

		snprintf(clk_name, sizeof(clk_name), "dclk_vp%d", vp->id);
		vp->dclk_rst = devm_reset_control_get_optional(vop2->dev, clk_name);
		if (IS_ERR(vp->dclk_rst)) {
			DRM_DEV_ERROR(vop2->dev, "failed to get dclk reset\n");
			return PTR_ERR(vp->dclk_rst);
		}

		vp->dclk = devm_clk_get(vop2->dev, clk_name);
		if (IS_ERR(vp->dclk)) {
			DRM_DEV_ERROR(vop2->dev, "failed to get %s\n", clk_name);
			return PTR_ERR(vp->dclk);
		}

		snprintf(clk_name, sizeof(clk_name), "dclk_src_vp%d", vp->id);
		vp->dclk_parent = devm_clk_get_optional(vop2->dev, clk_name);
		if (IS_ERR(vp->dclk_parent)) {
			DRM_DEV_ERROR(vop2->dev, "failed to get %s\n", clk_name);
			return PTR_ERR(vp->dclk_parent);
		}

		crtc = &vp->rockchip_crtc.crtc;

		port = of_graph_get_port_by_id(dev->of_node, i);
		if (!port) {
			DRM_DEV_ERROR(vop2->dev, "no port node found for video_port%d\n", i);
			return -ENOENT;
		}
		crtc->port = port;
		of_property_read_u32(port, "cursor-win-id", &vp->cursor_win_id);

		vp->sharp_disabled = of_property_read_bool(port, "sharp-disabled");

		plane_mask = vp->plane_mask;
		if (vop2_soc_is_rk3566()) {
			if ((vp->plane_mask & RK3566_MIRROR_PLANE_MASK) &&
			    (vp->plane_mask & ~RK3566_MIRROR_PLANE_MASK)) {
				plane_mask &= ~RK3566_MIRROR_PLANE_MASK;
			}
		}
		find_primary_plane = false;

		if (vp->primary_plane_phy_id >= 0) {
			win = vop2_find_win_by_phys_id(vop2, vp->primary_plane_phy_id);
			if (win && vop2_win_can_attach_to_vp(vp, win)) {
				find_primary_plane = true;
				win->type = DRM_PLANE_TYPE_PRIMARY;
			}
		}

		if (!find_primary_plane) {
			j = 0;
			while (j < vop2->registered_num_wins) {
				be_used_for_primary_plane = false;
				win = &vop2->win[j];
				j++;

				if (win->parent || (win->feature & WIN_FEATURE_CLUSTER_SUB))
					continue;

				if (win->type != DRM_PLANE_TYPE_PRIMARY)
					continue;

				if (!vop2_win_can_attach_to_vp(vp, win))
					continue;

				for (k = 0; k < vop2_data->nr_vps; k++) {
					if (win->phys_id == vop2->vps[k].primary_plane_phy_id) {
						be_used_for_primary_plane = true;
						break;
					}
				}

				if (be_used_for_primary_plane)
					continue;

				find_primary_plane = true;
				break;
			}

			if (find_primary_plane)
				vp->primary_plane_phy_id = win->phys_id;
		}

		if (!find_primary_plane) {
			DRM_DEV_ERROR(vop2->dev, "No primary plane find for video_port%d\n", i);
			break;
		} else {
			/* give lowest zpos for primary plane */
			win->zpos = registered_num_crtcs;
			if (vop2->disable_win_move)
				possible_crtcs = BIT(registered_num_crtcs);
			else
				possible_crtcs = vop2_win_get_possible_crtcs(vop2, win,
									     enabled_vp_mask);
			if (vop2_plane_init(vop2, win, possible_crtcs)) {
				DRM_DEV_ERROR(vop2->dev, "failed to init primary plane\n");
				break;
			}
			primary = &win->base;
		}

		/* some times we want a cursor window for some vp */
		if (vp->cursor_win_id < 0) {
			bool be_used_for_cursor_plane = false;

			j = 0;
			while (j < vop2->registered_num_wins) {
				win = &vop2->win[j++];

				if (win->parent || (win->feature & WIN_FEATURE_CLUSTER_SUB))
					continue;

				if (win->type != DRM_PLANE_TYPE_CURSOR)
					continue;

				if (!vop2_win_can_attach_to_vp(vp, win))
					continue;

				for (k = 0; k < vop2_data->nr_vps; k++) {
					if (vop2->vps[k].cursor_win_id == win->phys_id)
						be_used_for_cursor_plane = true;
				}
				if (be_used_for_cursor_plane)
					continue;
				vp->cursor_win_id = win->phys_id;
			}
		}

		if (vp->cursor_win_id >= 0) {
			cursor = vop2_cursor_plane_init(vp, enabled_vp_mask, registered_num_crtcs);
			if (!cursor)
				DRM_WARN("failed to init cursor plane for vp%d\n", vp->id);
			else
				DRM_DEV_INFO(vop2->dev, "%s as cursor plane for vp%d\n",
					     cursor->name, vp->id);
		}

		ret = drm_crtc_init_with_planes(drm_dev, crtc, primary, cursor, &vop2_crtc_funcs,
						"video_port%d", vp->id);
		if (ret) {
			DRM_DEV_ERROR(vop2->dev, "crtc init for video_port%d failed\n", i);
			return ret;
		}

		drm_crtc_helper_add(crtc, &vop2_crtc_helper_funcs);

		drm_flip_work_init(&vp->fb_unref_work, "fb_unref", vop2_fb_unref_worker);

		init_completion(&vp->dsp_hold_completion);
		init_completion(&vp->line_flag_completion);
		rockchip_register_crtc_funcs(crtc, &private_crtc_funcs);
		soc_id = vop2_soc_id_fixup(soc_id);
		drm_object_attach_property(&crtc->base, private->soc_id_prop, soc_id);
		drm_object_attach_property(&crtc->base, private->port_id_prop, vp->id);
		drm_object_attach_property(&crtc->base, private->aclk_prop, 0);
		drm_object_attach_property(&crtc->base, private->bg_prop, 0);
		drm_object_attach_property(&crtc->base, private->line_flag_prop, 0);
		drm_object_attach_property(&crtc->base, private->dimming_data_prop, 0);
		if (vp_data->feature & VOP_FEATURE_OVERSCAN) {
			drm_object_attach_property(&crtc->base,
						   drm_dev->mode_config.tv_left_margin_property, 100);
			drm_object_attach_property(&crtc->base,
						   drm_dev->mode_config.tv_right_margin_property, 100);
			drm_object_attach_property(&crtc->base,
						   drm_dev->mode_config.tv_top_margin_property, 100);
			drm_object_attach_property(&crtc->base,
						   drm_dev->mode_config.tv_bottom_margin_property, 100);
		}
		/*
		 * For vop3, user can switch planes between different CRTCs based
		 * on the &drm_plane.possible_crtcs in userspace, so the 'PLANE_MASK'
		 * property is not required.
		 */
		if (plane_mask && !is_vop3(vop2))
			vop2_crtc_create_plane_mask_property(vop2, crtc, plane_mask);

		if (vp->reserved_plane_phy_id != ROCKCHIP_VOP2_PHY_ID_INVALID)
			vop2_crtc_create_reserved_plane_mask_property(vop2, crtc);

		vop2_crtc_create_feature_property(vop2, crtc);
		vop2_crtc_create_vrr_property(vop2, crtc);

		if (vp_data->feature & (VOP_FEATURE_VIVID_HDR | VOP_FEATURE_DOVI))
			vop2_crtc_create_hdr_property(vop2, crtc);
		if ((vp_data->feature & VOP_FEATURE_POST_ACM) && !vp->mcu_timing.mcu_pix_total)
			vop2_crtc_create_post_acm_property(vop2, crtc);
		if (vp_data->feature & VOP_FEATURE_POST_CSC)
			vop2_crtc_create_post_csc_property(vop2, crtc);
		if (vp_data->feature & VOP_FEATURE_POST_SHARP)
			vop2_crtc_create_post_sharp_property(vop2, crtc);

		registered_num_crtcs++;
	}

	if (registered_num_crtcs == 0) {
		DRM_DEV_ERROR(vop2->dev, "No crtc register, please check dts config\n");
		return -ENODEV;
	}

	/*
	 * change the unused primary window to overlay window
	 */
	for (j = 0; j < vop2->registered_num_wins; j++) {
		win = &vop2->win[j];
		be_used_for_primary_plane = false;

		for (k = 0; k < vop2_data->nr_vps; k++) {
			if (vop2->vps[k].primary_plane_phy_id == win->phys_id) {
				be_used_for_primary_plane = true;
				break;
			}
		}

		if (win->type == DRM_PLANE_TYPE_PRIMARY &&
		    !be_used_for_primary_plane)
			win->type = DRM_PLANE_TYPE_OVERLAY;
	}

	/*
	 * create overlay planes of the leftover overlay win
	 * Create drm_planes for overlay windows with possible_crtcs restricted
	 */
	for (j = 0; j < vop2->registered_num_wins; j++) {
		win = &vop2->win[j];

		if (win->type != DRM_PLANE_TYPE_OVERLAY)
			continue;
		/*
		 * Only dual display on rk3568(which need two crtcs) need mirror win
		 */
		if (registered_num_crtcs < 2 && vop2_is_mirror_win(win))
			continue;
		/*
		 * zpos of overlay plane is higher than primary
		 * and lower than cursor
		 */
		win->zpos = registered_num_crtcs + overlay_plane_index;
		overlay_plane_index++;

		possible_crtcs = vop2_win_get_possible_crtcs(vop2, win, enabled_vp_mask);
		if (vop2->disable_win_move) {
			if (is_vop3(vop2)) {
				/*
				 * Set possible_crtcs of overlay plane to the lowest bit
				 * of exact possibel_crtcs calculated from enabled_vp_mask
				 * for vop3, whose wins may not support every video port.
				 */
				possible_crtcs = BIT(ffs(possible_crtcs) - 1);
			} else {
				crtc = vop2_find_crtc_by_plane_mask(vop2, win->phys_id);
				if (crtc)
					possible_crtcs = drm_crtc_mask(crtc);
			}
		}

		ret = vop2_plane_init(vop2, win, possible_crtcs);
		if (ret)
			DRM_WARN("failed to init overlay plane %s\n", win->name);
	}

	if (is_vop3(vop2))
		vop3_init_esmart_scale_engine(vop2);

	return registered_num_crtcs;
}

static void vop2_destroy_crtc(struct drm_crtc *crtc)
{
	struct vop2_video_port *vp = to_vop2_video_port(crtc);

	if (vp->hdr_lut_gem_obj)
		rockchip_gem_free_object(&vp->hdr_lut_gem_obj->base);

	if (vp->hdr_dynamic_metadata_gem_obj)
		rockchip_gem_free_object(&vp->hdr_dynamic_metadata_gem_obj->base);

	of_node_put(crtc->port);

	/*
	 * Destroy CRTC after drm_plane_cleanup() since vop2_disable_plane()
	 * references the CRTC.
	 */
	drm_crtc_cleanup(crtc);
	drm_flip_work_cleanup(&vp->fb_unref_work);
}

static int vop2_pd_data_init(struct vop2 *vop2)
{
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_power_domain_data *pd_data;
	struct vop2_power_domain *pd;
	int i;

	INIT_LIST_HEAD(&vop2->pd_list_head);

	for (i = 0; i < vop2_data->nr_pds; i++) {
		pd_data = &vop2_data->pd[i];
		pd = devm_kzalloc(vop2->dev, sizeof(*pd), GFP_KERNEL);
		if (!pd)
			return -ENOMEM;
		pd->vop2 = vop2;
		pd->data = pd_data;
		pd->vp_mask = 0;
		spin_lock_init(&pd->lock);
		list_add_tail(&pd->list, &vop2->pd_list_head);
		INIT_DELAYED_WORK(&pd->power_off_work, vop2_power_domain_off_work);
		if (pd_data->parent_id) {
			pd->parent = vop2_find_pd_by_id(vop2, pd_data->parent_id);
			if (!pd->parent) {
				DRM_DEV_ERROR(vop2->dev, "no parent pd find for pd%d\n", pd->data->id);
				return -EINVAL;
			}
		}
	}

	return 0;
}

static void vop2_dovi_data_init(struct vop2 *vop2)
{
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_dovi_core_data *dovi_core_data;
	struct vop2_dovi_core *dovi_core;
	int i;

	if (!vop2_data->dovi)
		return;

	for (i = 0; i < vop2_data->dovi->nr_dovi_cores; i++) {
		dovi_core = &vop2->dovi_cores[i];
		dovi_core_data = &vop2_data->dovi->dovi_core_data[i];
		dovi_core->id = dovi_core_data->id;
		dovi_core->regs = dovi_core_data->regs;
		dovi_core->vop2 = vop2;
	}
}

static void vop2_dsc_data_init(struct vop2 *vop2)
{
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_dsc_data *dsc_data;
	struct vop2_dsc *dsc;
	int i;

	for (i = 0; i < vop2_data->nr_dscs; i++) {
		dsc = &vop2->dscs[i];
		dsc_data = &vop2_data->dsc[i];
		dsc->id = dsc_data->id;
		dsc->max_slice_num = dsc_data->max_slice_num;
		dsc->max_linebuf_depth = dsc_data->max_linebuf_depth;
		dsc->min_bits_per_pixel = dsc_data->min_bits_per_pixel;
		dsc->regs = dsc_data->regs;
		dsc->attach_vp_id = -1;
		if (dsc_data->pd_id)
			dsc->pd = vop2_find_pd_by_id(vop2, dsc_data->pd_id);
	}
}

static int vop2_win_init(struct vop2 *vop2)
{
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_layer_data *layer_data;
	struct drm_prop_enum_list *plane_name_list;
	struct vop2_win *win;
	struct vop2_layer *layer;
	char name[DRM_PROP_NAME_LEN];
	char area_name[DRM_PROP_NAME_LEN];
	unsigned int num_wins = 0;
	uint8_t plane_id = 0;
	unsigned int i, j;

	for (i = 0; i < vop2_data->win_size; i++) {
		const struct vop2_win_data *win_data = &vop2_data->win[i];

		if (vop2_skip_shared_plane(vop2, win_data->phys_id))
			continue;
		win = &vop2->win[num_wins];
		win->name = win_data->name;
		win->regs = win_data->regs;
		win->offset = win_data->base;
		win->type = win_data->type;
		win->formats = win_data->formats;
		win->nformats = win_data->nformats;
		win->format_modifiers = win_data->format_modifiers;
		win->supported_rotations = win_data->supported_rotations;
		win->max_upscale_factor = win_data->max_upscale_factor;
		win->max_downscale_factor = win_data->max_downscale_factor;
		win->max_grids = win_data->max_grids;
		win->max_grids_per_row = win_data->max_grids_per_row;
		win->min_grids = win_data->min_grids;
		win->hsu_filter_mode = win_data->hsu_filter_mode;
		win->hsd_filter_mode = win_data->hsd_filter_mode;
		win->vsu_filter_mode = win_data->vsu_filter_mode;
		win->vsd_filter_mode = win_data->vsd_filter_mode;
		win->hsd_pre_filter_mode = win_data->hsd_pre_filter_mode;
		win->vsd_pre_filter_mode = win_data->vsd_pre_filter_mode;
		win->dly = win_data->dly;
		win->feature = win_data->feature;
		win->phys_id = win_data->phys_id;
		win->splice_win_id = win_data->splice_win_id;
		win->layer_sel_id = win_data->layer_sel_id;
		win->win_id = i;
		win->plane_id = plane_id++;
		win->area_id = 0;
		win->zpos = i;
		win->vop2 = vop2;
		win->axi_id = win_data->axi_id;
		win->axi_yrgb_id = win_data->axi_yrgb_id;
		win->axi_uv_id = win_data->axi_uv_id;
		win->possible_vp_mask = win_data->possible_vp_mask;
		win->reg_done_bit = win_data->reg_done_bit;
		win->csc_coe_offset = win_data->csc_coe_offset;
		win->dci_csc_coe_offset = win_data->dci_csc_coe_offset;
		win->csc_coe_bits = win_data->csc_coe_bits;
		win->crc_enable = win_data->crc_enable;
		win->crc_value_offset = win_data->crc_value_offset;
		win->crc = win_data->crc;

		if (win_data->pd_id)
			win->pd = vop2_find_pd_by_id(vop2, win_data->pd_id);

		num_wins++;

		if (!vop2->support_multi_area)
			continue;

		for (j = 0; j < win_data->area_size; j++) {
			struct vop2_win *area = &vop2->win[num_wins];
			const struct vop2_win_regs *regs = win_data->area[j];

			area->parent = win;
			area->offset = win->offset;
			area->regs = regs;
			area->type = DRM_PLANE_TYPE_OVERLAY;
			area->formats = win->formats;
			area->feature = win->feature;
			area->nformats = win->nformats;
			area->format_modifiers = win->format_modifiers;
			area->max_upscale_factor = win_data->max_upscale_factor;
			area->max_downscale_factor = win_data->max_downscale_factor;
			area->supported_rotations = win_data->supported_rotations;
			area->hsu_filter_mode = win_data->hsu_filter_mode;
			area->hsd_filter_mode = win_data->hsd_filter_mode;
			area->vsu_filter_mode = win_data->vsu_filter_mode;
			area->vsd_filter_mode = win_data->vsd_filter_mode;
			area->hsd_pre_filter_mode = win_data->hsd_pre_filter_mode;
			area->vsd_pre_filter_mode = win_data->vsd_pre_filter_mode;
			area->possible_vp_mask = win->possible_vp_mask;

			area->vop2 = vop2;
			area->win_id = i;
			area->phys_id = win->phys_id;
			area->area_id = j + 1;
			area->plane_id = plane_id++;
			snprintf(area_name, min(sizeof(area_name), strlen(win->name)), "%s", win->name);
			snprintf(name, sizeof(name), "%s%d", area_name, area->area_id);
			area->name = devm_kstrdup(vop2->dev, name, GFP_KERNEL);
			num_wins++;
		}
	}

	vop2->registered_num_wins = num_wins;

	if (soc_is_rk3566()) {
		for (i = 0; i < num_wins; i++) {
			win = &vop2->win[i];
			if (vop2_is_mirror_win(win))
				win->source_win = vop2_mirror_win_get_src(win);
		}
	}

	if (!is_vop3(vop2)) {
		for (i = 0; i < vop2_data->nr_layers; i++) {
			layer = &vop2->layers[i];
			layer_data = &vop2_data->layer[i];
			layer->id = layer_data->id;
			layer->regs = layer_data->regs;
		}
	}

	plane_name_list = devm_kzalloc(vop2->dev,
				       vop2->registered_num_wins * sizeof(*plane_name_list),
				       GFP_KERNEL);
	if (!plane_name_list) {
		DRM_DEV_ERROR(vop2->dev, "failed to alloc memory for plane_name_list\n");
		return -ENOMEM;
	}

	for (i = 0; i < vop2->registered_num_wins; i++) {
		win = &vop2->win[i];
		plane_name_list[i].type = win->plane_id;
		plane_name_list[i].name = win->name;
	}

	vop2->plane_name_list = plane_name_list;

	return 0;
}

#include "rockchip_vop2_clk.c"
static void post_buf_empty_work_event(struct work_struct *work)
{
	struct vop2 *vop2 = container_of(work, struct vop2, post_buf_empty_work);
	struct rockchip_drm_private *private = vop2->drm_dev->dev_private;
	struct vop2_video_port *vp = &vop2->vps[1];

	/*
	 * For RK3528, VP1 only supports NTSC and PAL mode(both interlace). If
	 * POST_BUF_EMPTY_INTR comes, it is needed to reset the p2i_en bit, in
	 * order to update the line parity flag, which ensures the correct order
	 * of odd and even lines.
	 */
	if (vop2->version == VOP_VERSION_RK3528) {
		if (atomic_read(&vp->post_buf_empty_flag) > 0) {
			atomic_set(&vp->post_buf_empty_flag, 0);

			mutex_lock(&private->ovl_lock);
			vop2_wait_for_fs_by_done_bit_status(vp);
			VOP_MODULE_SET(vop2, vp, p2i_en, 0);
			vop2_cfg_done(&vp->rockchip_crtc.crtc);
			vop2_wait_for_fs_by_done_bit_status(vp);
			mutex_unlock(&private->ovl_lock);

			vp->need_reset_p2i_flag = true;
		} else if (vp->need_reset_p2i_flag == true) {
			mutex_lock(&private->ovl_lock);
			vop2_wait_for_fs_by_done_bit_status(vp);
			VOP_MODULE_SET(vop2, vp, p2i_en, 1);
			vop2_cfg_done(&vp->rockchip_crtc.crtc);
			vop2_wait_for_fs_by_done_bit_status(vp);
			mutex_unlock(&private->ovl_lock);

			vp->need_reset_p2i_flag = false;
		}
	}
}

static void vop2_plane_mask_to_possible_vp_mask(struct vop2 *vop2)
{
	const struct vop2_data *vop2_data = vop2->data;
	struct vop2_video_port *vp;
	struct vop2_win *win;
	uint32_t plane_mask;
	uint32_t nr_planes;
	uint32_t phys_id;
	int i, j, k;

	for (i = 0; i < vop2->registered_num_wins; i++) {
		win = &vop2->win[i];
		win->possible_vp_mask = 0;
	}

	for (i = 0; i < vop2_data->nr_vps; i++) {
		vp = &vop2->vps[i];
		plane_mask = vp->plane_mask;
		nr_planes = hweight32(plane_mask);

		for (j = 0; j < nr_planes; j++) {
			phys_id = ffs(plane_mask) - 1;

			for (k = 0; k < vop2->registered_num_wins; k++) {
				win = &vop2->win[k];
				if (win->phys_id == phys_id)
					win->possible_vp_mask |= BIT(i);
			}

			plane_mask &= ~BIT(phys_id);
		}
	}
}

/*
 * The function checks whether the 'rockchip,plane-mask' property assigned
 * in DTS is valid.
 */
static bool vop2_plane_mask_check(struct vop2 *vop2)
{
	const struct vop2_data *vop2_data = vop2->data;
	struct vop2_video_port *vp;
	struct vop2_win *win;
	char *full_plane, *current_plane;
	u32 full_plane_mask = 0, plane_mask = 0, plane_mask_base = 0;
	u32 phys_id;
	u32 nr_planes;
	int primary_plane_id;
	int i, j;

	/*
	 * If plane_mask is assigned in DTS, then every plane need to be assigned to
	 * one of all the VPs, and no single plane can be assigned to more than one
	 * VP.
	 */
	for (i = 0; i < vop2_data->nr_vps; i++) {
		vp = &vop2->vps[i];
		plane_mask = vp->plane_mask;
		primary_plane_id = vp->primary_plane_phy_id;
		nr_planes = hweight32(plane_mask);

		/*
		 * If the plane mask and primary plane both are assigned in DTS, the
		 * primary plane should be included in the plane mask of VPx.
		 */
		if (plane_mask && primary_plane_id != ROCKCHIP_VOP2_PHY_ID_INVALID &&
		    !(BIT(primary_plane_id) & plane_mask)) {
			DRM_WARN("Invalid primary plane %s[0x%lx] for VP%d[plane mask: 0x%08x]\n",
				 vop2_plane_phys_id_to_string(primary_plane_id),
				 BIT(primary_plane_id), i, plane_mask);
			return false;
		}

		/*
		 * Every plane assigned to the specific VP should follow the constraints
		 * of default &vop2_win.possible_vp_mask.
		 */
		for (j = 0; j < nr_planes; j++) {
			phys_id = ffs(plane_mask) - 1;
			win = vop2_find_win_by_phys_id(vop2, phys_id);
			if (!win) {
				DRM_WARN("Invalid plane id %d in VP%d assigned plane mask\n",
					 phys_id, i);
				return false;
			}

			if (!(win->possible_vp_mask & BIT(i))) {
				DRM_WARN("%s can not attach to VP%d\n",
					 vop2_plane_phys_id_to_string(phys_id), i);
				return false;
			}

			plane_mask &= ~BIT(phys_id);
		}

		if (full_plane_mask & vop2->vps[i].plane_mask) {
			DRM_WARN("the same window can't be assigned to two vp\n");
			return false;
		}
		full_plane_mask |= vop2->vps[i].plane_mask;
	}

	/*
	 * For VOP3, the DTS assignment of plane_mask is not mandatory. If no plane_mask
	 * assignment, the planes can be switched between different CRTCs according to
	 * the &drm_plane.possible_crtcs.
	 */
	if (is_vop3(vop2) && !full_plane_mask)
		return true;

	if (vop2->shared_mode_res.shared_mode)
		plane_mask_base = vop2->shared_mode_res.plane_mask;
	else
		plane_mask_base = vop2_data->plane_mask_base;

	if (full_plane_mask != plane_mask_base) {
		full_plane = vop2_plane_mask_to_string(plane_mask_base);
		current_plane = vop2_plane_mask_to_string(plane_mask);
		DRM_WARN("all windows should be assigned, full plane mask: %s[0x%x], current plane mask: %s[0x%x]\n",
			 full_plane, vop2_data->plane_mask_base, current_plane, plane_mask);
		kfree(full_plane);
		kfree(current_plane);
		return false;
	}

	/*
	 * If plane_mask assigned in DTS is valid, then convert it to &vop2_win.possible_vp_mask
	 * and replace the default one with it.
	 */
	vop2_plane_mask_to_possible_vp_mask(vop2);

	return true;
}

static uint32_t vop2_vp_plane_mask_to_bitmap(const struct vop2_vp_plane_mask *vp_plane_mask)
{
	int layer_phy_id = 0;
	int plane_mask = 0;
	int i;

	for (i = 0; i < vp_plane_mask->attached_layers_nr; i++) {
		layer_phy_id = vp_plane_mask->attached_layers[i];
		plane_mask |= BIT(layer_phy_id);
	}

	return plane_mask;
}

static bool vop2_get_vp_of_status(struct device_node *vp_node)
{
	struct device_node *vp_sub_node;
	struct device_node *remote_node;
	bool vp_enable = false;

	for_each_child_of_node(vp_node, vp_sub_node) {
		remote_node = of_graph_get_remote_endpoint(vp_sub_node);
		vp_enable |= of_device_is_available(remote_node);
	}

	return vp_enable;
}

static void vop2_plane_mask_assign(struct vop2 *vop2, struct device_node *vop_out_node)
{
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_vp_plane_mask *plane_mask;
	struct device_node *child;
	int active_vp_num = 0;
	int vp_id;
	int splice_vp_id = -1;
	int i = 0;

	/*
	 * For VOP3, users can switch planes between different CRTCs base on the
	 * &drm_plane.possible_crtcs that exported to the userspace. Therefore,
	 * there is no need to set the &vop2_video_port.plane_mask and
	 * &vop2_video_port.primary_plane_phy_id by default, which are used to
	 * fix the binding relationship between the plane and the CRTC for VOP2.
	 */
	if (is_vop3(vop2)) {
		for (i = 0; i < vop2->data->nr_vps; i++) {
			vop2->vps[i].plane_mask = 0;
			vop2->vps[i].primary_plane_phy_id = ROCKCHIP_VOP2_PHY_ID_INVALID;
		}
		return;
	}

	for_each_child_of_node(vop_out_node, child) {
		if (vop2_get_vp_of_status(child))
			active_vp_num++;
	}

	if (vop2_soc_is_rk3566() && active_vp_num > 2)
		DRM_WARN("RK3566 only support 2 vps\n");
	plane_mask = vop2_data->plane_mask;
	plane_mask += (active_vp_num - 1) * ROCKCHIP_MAX_CRTC;

	i = 0;
	for_each_child_of_node(vop_out_node, child) {
		of_property_read_u32(child, "reg", &vp_id);

		if (vp_id == splice_vp_id)
			continue;

		if (vop2_get_vp_of_status(child)) {
			vop2->vps[vp_id].plane_mask = vop2_vp_plane_mask_to_bitmap(&plane_mask[i]);
			vop2->vps[vp_id].primary_plane_phy_id = plane_mask[i].primary_plane_id;
			i++;

			/*
			 * For rk3588, the main window should attach to the VP0 while
			 * the splice window should attach to the VP1 when the display
			 * mode is over 4k.
			 * If only one VP is enabled and the plane mask is not assigned
			 * in DTS, all main windows will be assigned to the enabled VPx,
			 * and all splice windows will be assigned to the VPx+1, in order
			 * to ensure that the splice mode work well.
			 */
			if (vop2->version == VOP_VERSION_RK3588) {
				if (active_vp_num == 1) {
					splice_vp_id = (vp_id + 1) % vop2->data->nr_vps;
					vop2->vps[splice_vp_id].plane_mask =
							vop2_vp_plane_mask_to_bitmap(&plane_mask[i]);
					vop2->vps[splice_vp_id].primary_plane_phy_id =
							plane_mask[i].primary_plane_id;
					continue;
				}
			}
		} else {
			vop2->vps[vp_id].plane_mask = 0;
			vop2->vps[vp_id].primary_plane_phy_id = ROCKCHIP_VOP2_PHY_ID_INVALID;
		}
	}
}

#ifdef CONFIG_PM_DEVFREQ
static struct monitor_dev_profile vop2_mdevp = {
	.type = MONITOR_TYPE_DEV,
	.low_temp_adjust = rockchip_monitor_dev_low_temp_adjust,
	.high_temp_adjust = rockchip_monitor_dev_high_temp_adjust,
	.check_rate_volt = rockchip_monitor_check_rate_volt,
};

static int devfreq_vop2_ondemand_func(struct devfreq *df, unsigned long *freq)
{
	struct vop2 *vop2 = df->data;

	if (vop2 && vop2->aclk_target_freq)
		*freq = vop2->aclk_target_freq;
	else
		*freq = df->previous_freq;

	return 0;
}

static int devfreq_vop2_ondemand_handler(struct devfreq *devfreq,
					 unsigned int event, void *data)
{
	return 0;
}

static struct devfreq_governor devfreq_vop2_ondemand = {
	.name = "vop2_ondemand",
	.get_target_freq = devfreq_vop2_ondemand_func,
	.event_handler = devfreq_vop2_ondemand_handler,
};

static int vop2_devfreq_target(struct device *dev, unsigned long *freq,
			       u32 flags)
{
	struct vop2 *vop2 = dev_get_drvdata(dev);
	struct rockchip_opp_info *opp_info = &vop2->opp_info;
	struct dev_pm_opp *opp;
	int ret = 0;

	if (!opp_info->is_rate_volt_checked)
		return -EINVAL;

	opp = devfreq_recommended_opp(dev, freq, flags);
	if (IS_ERR(opp)) {
		dev_err(dev, "Failed to find opp for %lu Hz\n", *freq);
		return PTR_ERR(opp);
	}
	dev_pm_opp_put(opp);

	if (*freq == vop2->aclk_current_freq)
		return 0;

	rockchip_opp_dvfs_lock(opp_info);
	ret = dev_pm_opp_set_rate(dev, *freq);
	if (!ret) {
		rockchip_drm_dbg(vop2->dev, VOP_DEBUG_CLK,
				 "Set VOP aclk from %ld to %ld", vop2->aclk_current_freq, *freq);
		vop2->aclk_current_freq = *freq;
		vop2->devfreq->last_status.current_frequency = *freq;
	}
	rockchip_opp_dvfs_unlock(opp_info);

	return ret;
}

static int vop2_devfreq_get_dev_status(struct device *dev,
				       struct devfreq_dev_status *stat)
{
	return 0;
}

static int vop2_devfreq_get_cur_freq(struct device *dev,
				     unsigned long *freq)
{
	struct vop2 *vop2 = dev_get_drvdata(dev);

	*freq = vop2->aclk_current_freq;

	return 0;
}

static struct devfreq_dev_profile vop2_devfreq_profile = {
	.target	= vop2_devfreq_target,
	.get_dev_status	= vop2_devfreq_get_dev_status,
	.get_cur_freq = vop2_devfreq_get_cur_freq,
};

static int rockchip_vop2_devfreq_init(struct vop2 *vop2)
{
	struct devfreq_dev_profile *dev_profile = &vop2_devfreq_profile;
	struct dev_pm_opp *opp;
	int ret = 0;

	ret = rockchip_init_opp_table(vop2->dev, &vop2->opp_info, NULL, "vop");
	if (ret) {
		dev_info(vop2->dev, "Unsupported VOP aclk dvfs\n");
		return ret;
	}

	vop2->aclk_current_freq = clk_get_rate(vop2->aclk);
	opp = devfreq_recommended_opp(vop2->dev, &vop2->aclk_current_freq, 0);
	if (IS_ERR(opp)) {
		ret = PTR_ERR(opp);
		goto err_remove_table;
	}
	dev_pm_opp_put(opp);
	dev_profile->initial_freq = vop2->aclk_current_freq;

	ret = devfreq_add_governor(&devfreq_vop2_ondemand);
	if (ret) {
		dev_err(vop2->dev, "failed to add vop2_ondemand governor\n");
		goto err_remove_table;
	}

	vop2->devfreq = devm_devfreq_add_device(vop2->dev, dev_profile, "vop2_ondemand",
						(void *)vop2);
	if (IS_ERR(vop2->devfreq)) {
		dev_err(vop2->dev, "failed to add devfreq\n");
		ret = PTR_ERR(vop2->devfreq);
		goto err_remove_governor;
	}

	vop2_mdevp.data = vop2->devfreq;
	vop2_mdevp.opp_info = &vop2->opp_info;
	vop2->mdev_info = rockchip_system_monitor_register(vop2->dev, &vop2_mdevp);
	if (IS_ERR(vop2->mdev_info)) {
		dev_dbg(vop2->dev, "without system monitor\n");
		vop2->mdev_info = NULL;
	}
	vop2->aclk_current_freq = clk_get_rate(vop2->aclk);
	vop2->aclk_target_freq = vop2->aclk_current_freq;
	vop2->devfreq->previous_freq = vop2->aclk_current_freq;
	if (vop2->devfreq->suspend_freq)
		vop2->devfreq->resume_freq = vop2->aclk_current_freq;
	vop2->devfreq->last_status.current_frequency = vop2->aclk_current_freq;
	vop2->devfreq->last_status.total_time = 1;
	vop2->devfreq->last_status.busy_time = 1;

	of_property_read_u32(vop2->dev->of_node, "rockchip,aclk-normal-mode-rates",
			     &vop2->aclk_mode_rate[ROCKCHIP_VOP_ACLK_NORMAL_MODE]);

	of_property_read_u32(vop2->dev->of_node, "rockchip,aclk-reset-mode-rates",
			     &vop2->aclk_mode_rate[ROCKCHIP_VOP_ACLK_RESET_MODE]);

	of_property_read_u32(vop2->dev->of_node, "rockchip,aclk-advanced-mode-rates",
			     &vop2->aclk_mode_rate[ROCKCHIP_VOP_ACLK_ADVANCED_MODE]);

	dev_err(vop2->dev, "Supported VOP aclk dvfs, normal mode:%d, reset mode:%d, advanced mode:%d\n",
			   vop2->aclk_mode_rate[ROCKCHIP_VOP_ACLK_NORMAL_MODE],
			   vop2->aclk_mode_rate[ROCKCHIP_VOP_ACLK_RESET_MODE],
			   vop2->aclk_mode_rate[ROCKCHIP_VOP_ACLK_ADVANCED_MODE]);

	return 0;

err_remove_governor:
	devfreq_remove_governor(&devfreq_vop2_ondemand);
err_remove_table:
	rockchip_uninit_opp_table(vop2->dev, &vop2->opp_info);

	return ret;
}

static void rockchip_vop2_devfreq_uninit(struct vop2 *vop2)
{
	if (vop2->mdev_info) {
		rockchip_system_monitor_unregister(vop2->mdev_info);
		vop2->mdev_info = NULL;
	}
	if (vop2->devfreq) {
		devfreq_remove_governor(&devfreq_vop2_ondemand);
		if (vop2_devfreq_profile.freq_table) {
			devm_kfree(vop2->dev, vop2_devfreq_profile.freq_table);
			vop2_devfreq_profile.freq_table = NULL;
			vop2_devfreq_profile.max_state = 0;
		}
		vop2->devfreq = NULL;
	}
	rockchip_uninit_opp_table(vop2->dev, &vop2->opp_info);
}
#else
static inline int rockchip_vop2_devfreq_init(struct vop2 *vop2)
{
	return 0;
}

static inline void rockchip_vop2_devfreq_uninit(struct vop2 *vop2)
{
}
#endif

static int vop2_of_get_gamma_lut(struct vop2 *vop2, struct device_node *dsp_lut_node, int vp_id)
{
	const struct vop2_data *vop2_data = vop2->data;
	const struct vop2_video_port_data *vp_data = &vop2_data->vp[vp_id];
	struct vop2_video_port *vp = &vop2->vps[vp_id];
	struct property *prop;
	u32 lut_len = vp_data->gamma_lut_len;
	int length = 0;
	int i = 0, j = 0;
	int ret = 0;

	if (!vop2->lut_res.regs || !lut_len)
		return 0;

	prop = of_find_property(dsp_lut_node, "gamma-lut", &length);
	if (!prop)
		return -EINVAL;

	vp->lut = devm_kmalloc_array(vop2->dev, lut_len, sizeof(*vp->lut), GFP_KERNEL);
	if (!vp->lut)
		return -ENOMEM;

	length >>= 2;
	if (length != vp_data->gamma_lut_len) {
		u32 r, g, b;
		u32 *lut;

		lut = kmalloc_array(length, sizeof(*lut), GFP_KERNEL);
		if (!lut) {
			devm_kfree(vop2->dev, vp->lut);
			vp->lut = NULL;
			return -ENOMEM;
		}

		ret = of_property_read_u32_array(dsp_lut_node, "gamma-lut", lut, length);
		if (ret) {
			devm_kfree(vop2->dev, vp->lut);
			vp->lut = NULL;
			kfree(lut);
			return -EINVAL;
		}

		/*
		 * In order to achieve the same gamma correction effect in different
		 * platforms, the following conversion helps to translate from 8bit
		 * gamma table with 256 parameters to 10bit gamma with 1024 parameters.
		 */
		for (i = 0; i < lut_len; i++) {
			j = i * length / lut_len;
			r = lut[j] / length / length * lut_len / length;
			g = lut[j] / length % length * lut_len / length;
			b = lut[j] % length * lut_len / length;

			vp->lut[i] = r * lut_len * lut_len + g * lut_len + b;
		}

		kfree(lut);
	} else {
		of_property_read_u32_array(dsp_lut_node, "gamma-lut", vp->lut, length);
	}
	vp->gamma_lut_active = true;

	return 0;
}

static void vop2_of_get_dsp_lut(struct vop2 *vop2, struct device_node *vp_node, int vp_id)
{
	struct device_node *dsp_lut_node;
	int ret = 0;

	dsp_lut_node = of_parse_phandle(vp_node, "dsp-lut", 0);
	if (dsp_lut_node) {
		ret = vop2_of_get_gamma_lut(vop2, dsp_lut_node, vp_id);
		if (ret)
			DRM_ERROR("load vp%d gamma-lut failed\n", vp_id);
	}
}

static void vop2_parse_shared_mode_resources(struct vop2 *vop2)
{
	struct device *dev = vop2->dev;

	of_property_read_u32(dev->of_node, "rockchip,shared-mode",
			     &vop2->shared_mode_res.shared_mode);
	if (vop2->shared_mode_res.shared_mode) {
		of_property_read_u32(dev->of_node, "rockchip,shared-mode-axi-id",
				     &vop2->shared_mode_res.axi_id);
		of_property_read_u32(dev->of_node, "rockchip,shared-mode-vp-mask",
				     &vop2->shared_mode_res.vp_mask);
		of_property_read_u32(dev->of_node, "rockchip,shared-mode-plane-mask",
				     &vop2->shared_mode_res.plane_mask);
		DRM_DEV_INFO(dev, "Enable shared mode[%d], use axi%d, vp mask:0x%x, plane-mask:0x%x\n",
			     vop2->shared_mode_res.shared_mode,
			     vop2->shared_mode_res.axi_id,
			     vop2->shared_mode_res.vp_mask,
			     vop2->shared_mode_res.plane_mask);
	}
}

static void vop2_parse_sync_vp_masks(struct vop2 *vop2)
{
	struct device *dev = vop2->dev;
	int num, i, j, k;
	u8 mask;

	num = of_property_read_variable_u8_array(dev->of_node, "rockchip,sync-vp-mask",
						 vop2->sync_vp_masks, 1, VOP2_MAX_SYNC_GROUPS);
	if (num < 0) {
		if (num != -EINVAL)
			dev_err(dev, "Failed to read sync-vp-mask: %d\n", num);
		return;
	}

	/* Drop the invalid groups and keep only the first of the duplicated ones */
	for (i = 0, j = 0; i < num; i++) {
		mask = vop2->sync_vp_masks[i];

		if (hweight8(mask) < 2) {
			dev_err(dev, "sync-vp-mask 0x%x has less than 2 VPs\n", mask);
			continue;
		}

		if (mask & ~(BIT(vop2->data->nr_vps) - 1)) {
			dev_err(dev, "sync-vp-mask 0x%x has VPs beyond %d\n",
				mask, vop2->data->nr_vps);
			continue;
		}

		for (k = 0; k < j; k++) {
			if (vop2->sync_vp_masks[k] == mask)
				break;
		}
		if (k < j) {
			dev_err(dev, "drop duplicated sync-vp-mask 0x%x\n", mask);
			continue;
		}

		vop2->sync_vp_masks[j++] = mask;
	}

	if (!j) {
		dev_err(dev, "no valid sync-vp-mask, disable the sync function\n");
		return;
	}

	vop2->num_sync_vp_masks = j;

	dev_info(dev, "Parse %d sync vp masks: %*ph\n",
		 vop2->num_sync_vp_masks, vop2->num_sync_vp_masks,
		 vop2->sync_vp_masks);
}

static int vop2_bind(struct device *dev, struct device *master, void *data)
{
	struct platform_device *pdev = to_platform_device(dev);
	const struct vop2_data *vop2_data;
	struct drm_device *drm_dev = data;
	struct rockchip_drm_private *private;
	struct vop2 *vop2;
	struct resource *res;
	size_t alloc_size;
	int ret, i;
	int num_wins = 0;
	int registered_num_crtcs;
	struct device_node *vop_out_node;
	struct device_node *mcu_timing_node;
	u8 enabled_vp_mask = 0;
	char *plane_mask_string, *disable_afbc_plane_string;

	vop2_data = of_device_get_match_data(dev);
	if (!vop2_data)
		return -ENODEV;

	/*
	 * The per-source region/counter arrays are statically sized to
	 * ROCKCHIP_CRC_REGION_NR; a larger platform value would overflow every
	 * loop over them, so reject it once here instead of clamping at
	 * each use site.
	 */
	if (vop2_data->crc_region_nr > ROCKCHIP_CRC_REGION_NR)
		return -EINVAL;

	/*
	 * Same for the interrupt bit layout of every CRC block the platform
	 * data declares (VP blocks and window blocks): reject once here
	 * instead of losing interrupts silently in vop2_crc_err_bit().
	 */
	if (vop2_data->crc_region_nr) {
		for (i = 0; i < vop2_data->nr_vps; i++) {
			const struct vop2_video_port_regs *regs = vop2_data->vp[i].regs;

			if (regs && regs->crc &&
			    !vop2_crc_irq_bits_valid(regs->crc, vop2_data->crc_region_nr)) {
				dev_err(dev, "video port %d: CRC irq bits exceed 32\n", i);
				return -EINVAL;
			}
		}
		for (i = 0; i < vop2_data->win_size; i++) {
			const struct vop2_crc_regs *crc = vop2_data->win[i].crc;

			if (crc && !vop2_crc_irq_bits_valid(crc, vop2_data->crc_region_nr)) {
				dev_err(dev, "%s: CRC irq bits exceed 32\n",
					vop2_data->win[i].name);
				return -EINVAL;
			}
		}
	}

	for (i = 0; i < vop2_data->win_size; i++) {
		const struct vop2_win_data *win_data = &vop2_data->win[i];

		num_wins += win_data->area_size + 1;
	}

	/* Allocate vop2 struct and its vop2_win array */
	alloc_size = struct_size(vop2, win, num_wins);
	vop2 = devm_kzalloc(dev, alloc_size, GFP_KERNEL);
	if (!vop2)
		return -ENOMEM;

	vop2->dev = dev;
	vop2->data = vop2_data;
	vop2->drm_dev = drm_dev;
	vop2->version = vop2_data->version;
	private = drm_dev->dev_private;
	/*
	 * 1. RK3566/RK3568/RK3588 VOP different VPs share one overlay logic,
	 *    so need use ovl lock to make sure they're mutually exclusive;
	 * 2. RK3528 need to reset the p2i_en bit when POST_BUF_EMPTY at
	 *    post_buf_empty_work_event(), the vop2_cfg_done() must exclusive
	 *    with userspace commit new frame.
	 */
	private->need_ovl_lock = vop2->version == VOP_VERSION_RK3528 ||
					vop2->version == VOP_VERSION_RK3568 ||
					vop2->version == VOP_VERSION_RK3588;

	dev_set_drvdata(dev, vop2);
	vop2_parse_shared_mode_resources(vop2);

	vop2->support_multi_area = of_property_read_bool(dev->of_node, "support-multi-area");
	vop2->disable_afbc_win = of_property_read_bool(dev->of_node, "disable-afbc-win");
	vop2->disable_win_move = of_property_read_bool(dev->of_node, "disable-win-move");
	vop2->skip_ref_fb = of_property_read_bool(dev->of_node, "skip-ref-fb");
	vop2->report_iommu_fault = of_property_read_bool(dev->of_node, "rockchip,report-iommu-fault");
	vop2->report_post_buf_empty = of_property_read_bool(dev->of_node, "rockchip,report-post-buf-empty");
	vop2->disable_wb = of_property_read_bool(dev->of_node, "rockchip,disable-writeback");
	vop2->extend_phy_pll_shared_mode = of_property_read_bool(dev->of_node,
							"rockchip,extend-phy-pll-shared-mode");
	if (!is_vop3(vop2) ||
	    vop2->version == VOP_VERSION_RK3528 || vop2->version == VOP_VERSION_RK3562)
		vop2->merge_irq = true;
	else
		vop2->merge_irq = of_property_read_bool(dev->of_node, "rockchip,vop-merge-irq");

	ret = vop2_pd_data_init(vop2);
	if (ret)
		return ret;
	/*
	 * esmart lb mode default config at vop2_reg.c vop2_data.esmart_lb_mode,
	 * you can rewrite at dts vop node:
	 *
	 * VOP3_ESMART_8K_MODE = 0,
	 * VOP3_ESMART_4K_4K_MODE = 1,
	 * VOP3_ESMART_4K_2K_2K_MODE = 2,
	 * VOP3_ESMART_2K_2K_2K_2K_MODE = 3,
	 *
	 * &vop {
	 *	 esmart_lb_mode = /bits/ 8 <2>;
	 * };
	 */
	ret = of_property_read_u8(dev->of_node, "esmart_lb_mode", &vop2->esmart_lb_mode);
	if (ret < 0 || vop2->esmart_lb_mode >= VOP3_ESMART_LB_MODE_MAX)
		vop2->esmart_lb_mode = vop2->data->esmart_lb_mode;

	/*
	 * Disable AFBC support for specific windows via DTS.
	 * This avoids the Cluster0/Cluster1 enable order constraint on RK3572.
	 *
	 * example:
	 * &vop {
	 *     rockchip,disable-afbc-mask = <(1 << ROCKCHIP_VOP2_CLUSTER1)>;
	 * };
	 */
	of_property_read_u32(dev->of_node, "rockchip,disable-afbc-mask", &vop2->disable_afbc_mask);
	if (vop2->disable_afbc_mask) {
		disable_afbc_plane_string = vop2_plane_mask_to_string(vop2->disable_afbc_mask);
		if (disable_afbc_plane_string) {
			DRM_DEV_INFO(dev, "AFBC disabled for windows: %s[0x%x]\n",
				     disable_afbc_plane_string, vop2->disable_afbc_mask);
			kfree(disable_afbc_plane_string);
		}
	}

	ret = vop2_win_init(vop2);
	if (ret)
		return ret;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "regs");
	if (!res) {
		DRM_DEV_ERROR(vop2->dev, "failed to get vop2 register byname\n");
		return -EINVAL;
	}

	vop2->base_res.regs = devm_ioremap_resource(dev, res);
	if (IS_ERR(vop2->base_res.regs))
		return PTR_ERR(vop2->base_res.regs);

	vop2->base_res.res = res;
	vop2->len = resource_size(res);

	vop2->regsbak = devm_kzalloc(dev, vop2->len, GFP_KERNEL);
	if (!vop2->regsbak)
		return -ENOMEM;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "gamma_lut");
	if (res) {
		vop2->lut_res.regs = devm_ioremap_resource(dev, res);
		if (IS_ERR(vop2->lut_res.regs))
			return PTR_ERR(vop2->lut_res.regs);

		vop2->lut_res.res = res;
	}

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "acm_regs");
	if (res) {
		vop2->acm_res.regs = devm_ioremap_resource(dev, res);
		if (IS_ERR(vop2->acm_res.regs))
			return PTR_ERR(vop2->acm_res.regs);

		vop2->acm_res.res = res;
	}

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "sharp_regs");
	if (res) {
		vop2->sharp_res.regs = devm_ioremap_resource(dev, res);
		if (IS_ERR(vop2->sharp_res.regs))
			return PTR_ERR(vop2->sharp_res.regs);

		vop2->sharp_res.res = res;
	}

	vop2->sys_grf = syscon_regmap_lookup_by_phandle(dev->of_node, "rockchip,grf");
	vop2->grf = syscon_regmap_lookup_by_phandle(dev->of_node, "rockchip,vop-grf");
	vop2->vo1_grf = syscon_regmap_lookup_by_phandle(dev->of_node, "rockchip,vo1-grf");
	vop2->sys_pmu = syscon_regmap_lookup_by_phandle(dev->of_node, "rockchip,pmu");
	vop2->ioc_grf = syscon_regmap_lookup_by_phandle(dev->of_node, "rockchip,ioc-grf");

	vop2->hclk = devm_clk_get(vop2->dev, "hclk_vop");
	if (IS_ERR(vop2->hclk)) {
		DRM_DEV_ERROR(vop2->dev, "failed to get hclk source\n");
		return PTR_ERR(vop2->hclk);
	}
	vop2->aclk = devm_clk_get(vop2->dev, "aclk_vop");
	if (IS_ERR(vop2->aclk)) {
		DRM_DEV_ERROR(vop2->dev, "failed to get aclk source\n");
		return PTR_ERR(vop2->aclk);
	}

	vop2->pclk = devm_clk_get_optional(vop2->dev, "pclk_vop");
	if (IS_ERR(vop2->pclk)) {
		DRM_DEV_ERROR(vop2->dev, "failed to get pclk source\n");
		return PTR_ERR(vop2->pclk);
	}

	vop2->aclk_dovi = devm_clk_get_optional(vop2->dev, "aclk_dovi");
	if (IS_ERR(vop2->aclk_dovi)) {
		DRM_DEV_ERROR(vop2->dev, "failed to get aclk dovi source\n");
		return PTR_ERR(vop2->aclk_dovi);
	}

	vop2->aclk_div2_src = devm_clk_get_optional(vop2->dev, "aclk_vop_div2_src");
	if (IS_ERR(vop2->aclk_div2_src)) {
		DRM_DEV_ERROR(vop2->dev, "failed to get aclk div2 src\n");
		return PTR_ERR(vop2->aclk_div2_src);
	}

	vop2->aclk_root = devm_clk_get_optional(vop2->dev, "aclk_vop_root");
	if (IS_ERR(vop2->aclk_root)) {
		DRM_DEV_ERROR(vop2->dev, "failed to get aclk vop root\n");
		return PTR_ERR(vop2->aclk_root);
	}

	vop2->ahb_rst = devm_reset_control_get_optional(vop2->dev, "ahb");
	if (IS_ERR(vop2->ahb_rst)) {
		DRM_DEV_ERROR(vop2->dev, "failed to get ahb reset\n");
		return PTR_ERR(vop2->ahb_rst);
	}

	vop2->axi_rst = devm_reset_control_get_optional(vop2->dev, "axi");
	if (IS_ERR(vop2->axi_rst)) {
		DRM_DEV_ERROR(vop2->dev, "failed to get axi reset\n");
		return PTR_ERR(vop2->axi_rst);
	}

	vop2->csu_aclk = rockchip_csu_get(dev, "aclk");
	if (IS_ERR(vop2->csu_aclk))
		vop2->csu_aclk = NULL;

	vop2->irq = platform_get_irq(pdev, 0);
	if (vop2->irq < 0) {
		DRM_DEV_ERROR(dev, "cannot find irq for vop2\n");
		return vop2->irq;
	}

	vop_out_node = of_get_child_by_name(dev->of_node, "ports");
	if (vop_out_node) {
		struct device_node *child;

		for_each_child_of_node(vop_out_node, child) {
			u32 plane_mask = 0;
			u32 primary_plane_phy_id = ROCKCHIP_VOP2_PHY_ID_INVALID;
			u32 reserved_plane_phy_id = ROCKCHIP_VOP2_PHY_ID_INVALID;
			u32 vp_id = 0;
			u32 val = 0;

			of_property_read_u32(child, "rockchip,plane-mask", &plane_mask);
			of_property_read_u32(child, "rockchip,primary-plane", &primary_plane_phy_id);
			of_property_read_u32(child, "reg", &vp_id);

			if (vop2_skip_shared_vp(vop2, vp_id))
				continue;
			vop2->vps[vp_id].plane_mask = plane_mask;
			if (plane_mask)
				vop2->vps[vp_id].primary_plane_phy_id = primary_plane_phy_id;
			else
				vop2->vps[vp_id].primary_plane_phy_id = ROCKCHIP_VOP2_PHY_ID_INVALID;
			if (!of_property_read_u32(child, "rockchip,reserved-plane", &reserved_plane_phy_id))
				vop2->vps[vp_id].reserved_plane_phy_id = reserved_plane_phy_id;
			else
				vop2->vps[vp_id].reserved_plane_phy_id = ROCKCHIP_VOP2_PHY_ID_INVALID;
			vop2->vps[vp_id].xmirror_en = of_property_read_bool(child, "xmirror-enable");

			ret = of_clk_set_defaults(child, false);
			if (ret) {
				DRM_DEV_ERROR(dev, "Failed to set clock defaults %d\n", ret);
				return ret;
			}

			mcu_timing_node = of_get_child_by_name(child, "mcu-timing");
			if (mcu_timing_node) {
				if (!of_property_read_u32(mcu_timing_node, "mcu-pix-total", &val))
					vop2->vps[vp_id].mcu_timing.mcu_pix_total = val;
				if (!of_property_read_u32(mcu_timing_node, "mcu-cs-pst", &val))
					vop2->vps[vp_id].mcu_timing.mcu_cs_pst = val;
				if (!of_property_read_u32(mcu_timing_node, "mcu-cs-pend", &val))
					vop2->vps[vp_id].mcu_timing.mcu_cs_pend = val;
				if (!of_property_read_u32(mcu_timing_node, "mcu-rw-pst", &val))
					vop2->vps[vp_id].mcu_timing.mcu_rw_pst = val;
				if (!of_property_read_u32(mcu_timing_node, "mcu-rw-pend", &val))
					vop2->vps[vp_id].mcu_timing.mcu_rw_pend = val;
				if (!of_property_read_u32(mcu_timing_node, "mcu-hold-mode", &val))
					vop2->vps[vp_id].mcu_timing.mcu_hold_mode = val;
			}

			vop2_of_get_dsp_lut(vop2, child, vp_id);

			if (vop2_get_vp_of_status(child))
				enabled_vp_mask |= BIT(vp_id);

			vop2->vps[vp_id].pixel_shift.enable =
				of_property_read_bool(child, "rockchip,pixel-shift-enable");

			vop2->vps[vp_id].bypass_mode = of_property_read_bool(child,
									     "rockchip,bypass-mode");
		}

		if (!vop2_plane_mask_check(vop2)) {
			DRM_WARN("use default plane mask\n");
			vop2_plane_mask_assign(vop2, vop_out_node);
		}

		for (i = 0; i < vop2->data->nr_vps; i++) {
			if (vop2_skip_shared_vp(vop2, i))
				continue;
			plane_mask_string = vop2_plane_mask_to_string(vop2->vps[i].plane_mask);
			DRM_DEV_INFO(dev, "vp%d assign plane mask: %s[0x%x], primary plane phy id: %s[%d]\n",
				     i, plane_mask_string, vop2->vps[i].plane_mask,
				     vop2_plane_phys_id_to_string(vop2->vps[i].primary_plane_phy_id),
				     vop2->vps[i].primary_plane_phy_id);
			kfree(plane_mask_string);
		}
	}

	vop2_parse_sync_vp_masks(vop2);

	vop2_extend_clk_init(vop2);
	spin_lock_init(&vop2->reg_lock);
	spin_lock_init(&vop2->irq_lock);
	mutex_init(&vop2->vop2_lock);

	if (vop2->version == VOP_VERSION_RK3528) {
		atomic_set(&vop2->vps[1].post_buf_empty_flag, 0);
		vop2->workqueue = create_workqueue("post_buf_empty_wq");
		INIT_WORK(&vop2->post_buf_empty_work, post_buf_empty_work_event);
	}

	vop2_dovi_data_init(vop2);
	vop2_dsc_data_init(vop2);

	registered_num_crtcs = vop2_create_crtc(vop2, enabled_vp_mask);
	if (registered_num_crtcs <= 0)
		return -ENODEV;

	ret = vop2_gamma_init(vop2);
	if (ret)
		return ret;
	vop2_clk_init(vop2);
	vop2_cubic_lut_init(vop2);
	if (!vop2->disable_wb)
		vop2_wb_connector_init(vop2, registered_num_crtcs);
	rockchip_drm_dma_init_device(drm_dev, vop2->dev);
	pm_runtime_enable(&pdev->dev);
	rockchip_vop2_devfreq_init(vop2);

	/**
	 * At MOS environment, the irq handle may be triggered immediately
	 * after request irq, the irq handle maybe access vop2 memory, e.g.,
	 * vop3_vp_isr() -> vop2_wb_handler() access vop2->wb->regs,
	 * so move devm_request_irq() to the end of this function to make sure
	 * vop2 is initialized.
	 */
	if (vop2->merge_irq == false)
		ret = devm_request_irq(dev, vop2->irq, vop3_sys_isr, IRQF_SHARED, dev_name(dev), vop2);
	else
		ret = devm_request_irq(dev, vop2->irq, vop2_isr, IRQF_SHARED, dev_name(dev), vop2);
	if (ret)
		return ret;

	if (vop2->shared_mode_res.shared_mode == ROCKCHIP_VOP2_SHARED_MODE_PRIMARY) {
		vop2->virtual_irq = platform_get_irq_byname(pdev, "vop-virtual-irq");
		if (vop2->virtual_irq < 0) {
			DRM_DEV_ERROR(dev, "cannot find vop2 virtual_irq: %d\n", vop2->virtual_irq);
			return vop2->virtual_irq;
		}
	}

	if (vop2->merge_irq == false) {
		struct drm_crtc *crtc;
		char irq_name[12];

		drm_for_each_crtc(crtc, drm_dev) {
			struct vop2_video_port *vp = to_vop2_video_port(crtc);

			if (vop2_skip_shared_vp(vop2, vp->id))
				continue;
			snprintf(irq_name, sizeof(irq_name), "vop-vp%d", vp->id);

			vp->irq = platform_get_irq_byname(pdev, irq_name);
			if (vp->irq < 0) {
				DRM_DEV_ERROR(dev, "cannot find irq for vop2 vp%d\n", vp->id);
				return vp->irq;
			}

			ret = devm_request_irq(dev, vp->irq, vop3_vp_isr, IRQF_SHARED, dev_name(dev), vp);
			if (ret) {
				DRM_DEV_ERROR(dev, "request irq for vop2 vp%d failed\n", vp->id);
				return ret;
			}
		}
	}

	return 0;
}

static void vop2_unbind(struct device *dev, struct device *master, void *data)
{
	struct vop2 *vop2 = dev_get_drvdata(dev);
	struct drm_device *drm_dev = vop2->drm_dev;
	struct list_head *plane_list = &drm_dev->mode_config.plane_list;
	struct list_head *crtc_list = &drm_dev->mode_config.crtc_list;
	struct drm_crtc *crtc, *tmpc;
	struct drm_plane *plane, *tmpp;

	rockchip_vop2_devfreq_uninit(vop2);
	pm_runtime_disable(dev);

	list_for_each_entry_safe(plane, tmpp, plane_list, head)
		drm_plane_cleanup(plane);

	list_for_each_entry_safe(crtc, tmpc, crtc_list, head)
		vop2_destroy_crtc(crtc);

	vop2_wb_connector_destory(vop2);
}

const struct component_ops vop2_component_ops = {
	.bind = vop2_bind,
	.unbind = vop2_unbind,
};
EXPORT_SYMBOL_GPL(vop2_component_ops);
