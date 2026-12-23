#ifndef RK_RGA_H
#define RK_RGA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct rk_dmabuf {
	int fd;
	void *virt;
	size_t size;
	bool cached;
	char heap_name[40];
};

struct rk_rga_ctx {
	int fd;
	char version[32];
	bool y400_unsupported;
};

int rk_dmabuf_alloc(struct rk_dmabuf *buf, size_t size, bool cached);
void rk_dmabuf_free(struct rk_dmabuf *buf);
int rk_dmabuf_sync(const struct rk_dmabuf *buf, bool start, bool read, bool write);

int rk_rga_open(struct rk_rga_ctx **out);
void rk_rga_close(struct rk_rga_ctx *ctx);

/*
 * Hardware NV12 (dmabuf fd) -> RGB888 (dmabuf) with aspect-preserving letterbox.
 * Only fills the 114 gray border when (src_w, src_h) or target dimensions change.
 */
int rk_rga_nv12_to_rgb_letterbox(struct rk_rga_ctx *ctx,
				 int src_fd,
				 unsigned int src_w, unsigned int src_h,
				 unsigned int hstride, unsigned int vstride,
				 struct rk_dmabuf *dst_buf,
				 unsigned int dst_w, unsigned int dst_h,
				 unsigned int *cached_src_w,
				 unsigned int *cached_src_h,
				 float *out_scale,
				 unsigned int *out_pad_x,
				 unsigned int *out_pad_y);

/*
 * Hardware NV12 (dmabuf fd) -> RGB888 (dmabuf) full-frame scale (e.g. thumbnails).
 */
int rk_rga_nv12_to_rgb_scale(struct rk_rga_ctx *ctx,
			     int src_fd,
			     unsigned int src_w, unsigned int src_h,
			     unsigned int hstride, unsigned int vstride,
			     const struct rk_dmabuf *dst_buf,
			     unsigned int dst_w, unsigned int dst_h);

/*
 * Hardware NV12 (dmabuf fd) -> 8-bit luma downscale (dst_w * dst_h bytes in
 * the leading Y plane of dst_buf). Caller should allocate dst_buf with size
 * >= dst_w * dst_h * 3 / 2 so fallback to NV12 output works seamlessly if the
 * hardware declines YCbCr_400 output.
 */
int rk_rga_nv12_to_luma(struct rk_rga_ctx *ctx,
			int src_fd,
			unsigned int src_w, unsigned int src_h,
			unsigned int hstride, unsigned int vstride,
			const struct rk_dmabuf *dst_buf,
			unsigned int dst_w, unsigned int dst_h);

#endif
