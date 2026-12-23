#ifndef RK_RGA_UAPI_H
#define RK_RGA_UAPI_H

/*
 * Userspace UAPI subset matching Rockchip multi_rga kernel driver
 * (drivers/video/rockchip/rga3/include/rga.h, v1.3.x).
 * Layout of struct rga_req must match the kernel header byte-for-byte.
 */

#include <stdint.h>
#include <sys/ioctl.h>

#define RGA_IOC_MAGIC			'r'
#define RGA_IOW(nr, type)		_IOW(RGA_IOC_MAGIC, nr, type)
#define RGA_IOR(nr, type)		_IOR(RGA_IOC_MAGIC, nr, type)
#define RGA_IOWR(nr, type)		_IOWR(RGA_IOC_MAGIC, nr, type)

#define RGA_IOC_GET_DRVIER_VERSION	RGA_IOR(0x1, struct rga_version_t)
#define RGA_IOC_GET_HW_VERSION		RGA_IOR(0x2, struct rga_hw_versions_t)
#define RGA_IOC_IMPORT_BUFFER		RGA_IOWR(0x3, struct rga_buffer_pool)
#define RGA_IOC_RELEASE_BUFFER		RGA_IOW(0x4, struct rga_buffer_pool)

#define RGA_BLIT_SYNC			0x5017
#define RGA_BLIT_ASYNC			0x5018
#define RGA_FLUSH			0x5019
#define RGA_GET_RESULT			0x501a
#define RGA_GET_VERSION			0x501b

#define RGA_Y2R_BT601_LIMIT		(0x1 << 0)
#define RGA_Y2R_BT601_FULL		(0x2 << 0)
#define RGA_Y2R_BT709_LIMIT		(0x3 << 0)

#define RGA_DMA_BUFFER			0
#define RGA_VIRTUAL_ADDRESS		1
#define RGA_PHYSICAL_ADDRESS		2

#define RGA_BITBLT_MODE			0x0
#define RGA_COLOR_FILL_MODE		0x2

#define RGA_RASTER_MODE			(0x1 << 0)

#define RGA_INTERP_DEFAULT		0x0
#define RGA_INTERP_LINEAR		0x1
#define RGA_INTERP_BICUBIC		0x2
#define RGA_INTERP_AVERAGE		0x3

#define RGA_FORMAT_RGBA_8888		0x0
#define RGA_FORMAT_RGBX_8888		0x1
#define RGA_FORMAT_RGB_888		0x2
#define RGA_FORMAT_BGRA_8888		0x3
#define RGA_FORMAT_BGR_888		0x7
#define RGA_FORMAT_YCbCr_422_SP		0x8
#define RGA_FORMAT_YCbCr_420_SP		0xa
#define RGA_FORMAT_YCrCb_420_SP		0xe
#define RGA_FORMAT_YCbCr_400		0x15

#define RGA_VERSION_SIZE		16
#define RGA_HW_SIZE			5

struct rga_version_t {
	uint32_t major;
	uint32_t minor;
	uint32_t revision;
	uint8_t str[RGA_VERSION_SIZE];
};

struct rga_hw_versions_t {
	struct rga_version_t version[RGA_HW_SIZE];
	uint32_t size;
};

struct rga_memory_parm {
	uint32_t width;
	uint32_t height;
	uint32_t format;
	uint32_t size;
};

struct rga_external_buffer {
	uint64_t memory;
	uint32_t type;
	uint32_t handle;
	struct rga_memory_parm memory_parm;
	uint8_t reserve[252];
};

struct rga_buffer_pool {
	uint64_t buffers_ptr;
	uint32_t size;
};

struct rga_color_fill_t {
	int16_t gr_x_a;
	int16_t gr_y_a;
	int16_t gr_x_b;
	int16_t gr_y_b;
	int16_t gr_x_g;
	int16_t gr_y_g;
	int16_t gr_x_r;
	int16_t gr_y_r;
};

struct rga_fading_t {
	uint8_t b;
	uint8_t g;
	uint8_t r;
	uint8_t res;
};

struct rga_mmu_t {
	uint8_t mmu_en;
	uint64_t base_addr;
	uint32_t mmu_flag;
};

struct rga_rect_t {
	uint16_t xmin;
	uint16_t xmax;
	uint16_t ymin;
	uint16_t ymax;
};

struct rga_point_t {
	uint16_t x;
	uint16_t y;
};

struct rga_line_draw_t {
	struct rga_point_t start_point;
	struct rga_point_t end_point;
	uint32_t color;
	uint32_t flag;
	uint32_t line_width;
};

struct rga_csc_coe {
	int16_t r_v;
	int16_t g_y;
	int16_t b_u;
	int32_t off;
};

struct rga_full_csc {
	uint8_t flag;
	struct rga_csc_coe coe_y;
	struct rga_csc_coe coe_u;
	struct rga_csc_coe coe_v;
};

struct rga_csc_range {
	uint16_t max;
	uint16_t min;
};

struct rga_csc_clip {
	struct rga_csc_range y;
	struct rga_csc_range uv;
};

struct rga_mosaic_info {
	uint8_t enable;
	uint8_t mode;
};

struct rga_gauss_config {
	uint32_t size;
	uint64_t coe_ptr;
};

struct rga_osd_invert_factor {
	uint8_t alpha_max;
	uint8_t alpha_min;
	uint8_t yg_max;
	uint8_t yg_min;
	uint8_t crb_max;
	uint8_t crb_min;
};

struct rga_color {
	union {
		struct {
			uint8_t red;
			uint8_t green;
			uint8_t blue;
			uint8_t alpha;
		};
		uint32_t value;
	};
};

struct rga_osd_bpp2 {
	uint8_t ac_swap;
	uint8_t endian_swap;
	struct rga_color color0;
	struct rga_color color1;
};

struct rga_osd_mode_ctrl {
	uint8_t mode;
	uint8_t direction_mode;
	uint8_t width_mode;
	uint16_t block_fix_width;
	uint8_t block_num;
	uint16_t flags_index;
	uint8_t color_mode;
	uint8_t invert_flags_mode;
	uint8_t default_color_sel;
	uint8_t invert_enable;
	uint8_t invert_mode;
	uint8_t invert_thresh;
	uint8_t unfix_index;
};

struct rga_osd_info {
	uint8_t enable;
	struct rga_osd_mode_ctrl mode_ctrl;
	struct rga_osd_invert_factor cal_factor;
	struct rga_osd_bpp2 bpp2_info;
	union {
		struct {
			uint32_t last_flags0;
			uint32_t last_flags1;
		};
		uint64_t last_flags;
	};
	union {
		struct {
			uint32_t cur_flags0;
			uint32_t cur_flags1;
		};
		uint64_t cur_flags;
	};
};

struct rga_pre_intr_info {
	uint8_t enable;
	uint8_t read_intr_en;
	uint8_t write_intr_en;
	uint8_t read_hold_en;
	uint32_t read_threshold;
	uint32_t write_start;
	uint32_t write_step;
};

struct rga_img_info_t {
	uint64_t yrgb_addr;
	uint64_t uv_addr;
	uint64_t v_addr;
	uint32_t format;

	uint16_t act_w;
	uint16_t act_h;
	uint16_t x_offset;
	uint16_t y_offset;

	uint16_t vir_w;
	uint16_t vir_h;

	uint16_t endian_mode;
	uint16_t alpha_swap;

	uint16_t rotate_mode;
	uint16_t rd_mode;

	uint16_t compact_mode;
	uint16_t is_10b_endian;

	uint16_t enable;
};

struct rga_feature {
	uint32_t global_alpha_en:1;
	uint32_t full_csc_clip_en:1;
	uint32_t user_close_fence:1;
};

struct rga_interp {
	uint8_t horiz:4;
	uint8_t verti:4;
};

struct rga_rgba5551_alpha {
	uint16_t flags;
	uint8_t alpha0;
	uint8_t alpha1;
};

struct rga_req {
	uint8_t render_mode;

	struct rga_img_info_t src;
	struct rga_img_info_t dst;
	struct rga_img_info_t pat;

	union {
		struct {
			uint32_t comps_handle;
			uint32_t pattern_handle;
		};
		uint64_t rop_mask_addr;
	};

	union {
		struct {
			uint32_t comps_addr;
			uint32_t pattern_addr;
		};
		uint64_t LUT_addr;
	};

	struct rga_rect_t clip;

	int32_t sina;
	int32_t cosa;

	union {
		struct {
			uint16_t alpha_rop_enable:1;
			uint16_t rop_enable:1;
			uint16_t fading_enable:1;
			uint16_t PD_enable:1;
			uint16_t alpha_cal_mode_sel:1;
			uint16_t dither_enable:1;
			uint16_t gradient_fill_mode_sel:1;
			uint16_t AA_enable:1;
			uint16_t nn_quantize:1;
			uint16_t real_color_mode:1;
			uint16_t secure_access:1;
			uint16_t cfa_enable:1;
		};
		uint16_t alpha_rop_flag;
	};

	union {
		struct rga_interp interp;
		uint8_t scale_mode;
	};

	uint32_t color_key_max;
	uint32_t color_key_min;

	uint32_t fg_color;
	uint32_t bg_color;

	struct rga_color_fill_t gr_color;
	struct rga_line_draw_t line_draw_info;
	struct rga_fading_t fading;

	uint8_t PD_mode;
	uint8_t alpha_global_value;
	uint16_t rop_code;
	uint8_t bsfilter_flag;
	uint8_t palette_mode;
	uint8_t yuv2rgb_mode;
	uint8_t endian_mode;
	uint8_t rotate_mode;
	uint8_t color_fill_mode;

	struct rga_mmu_t mmu_info;

	uint8_t alpha_rop_mode;
	uint8_t src_trans_mode;
	uint8_t dither_mode;

	struct rga_full_csc full_csc;

	int32_t in_fence_fd;
	uint8_t core;
	uint8_t priority;
	int32_t out_fence_fd;

	uint8_t handle_flag;

	struct rga_mosaic_info mosaic_info;

	uint8_t uvhds_mode;
	uint8_t uvvds_mode;

	struct rga_osd_info osd_info;
	struct rga_pre_intr_info pre_intr_info;

	uint8_t fg_global_alpha;
	uint8_t bg_global_alpha;

	struct rga_feature feature;
	struct rga_csc_clip full_csc_clip;
	struct rga_rgba5551_alpha rgba5551_alpha;
	struct rga_gauss_config gauss_config;

	uint32_t cfa_ctrl0;
	uint32_t cfa_ctrl1;
	uint32_t cfa_apattern;
	uint32_t cfa_dither_coe05;
	uint32_t cfa_dither_coe6b;

	uint8_t reservr[4];
};

#endif
