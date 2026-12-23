#define _GNU_SOURCE

#include "rk_rga.h"
#include "rk_rga_uapi.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

/* Standard Linux DMA-Heap & DMA-BUF sync UAPI (inline for older toolchain sysroots) */
#ifndef DMA_HEAP_IOC_MAGIC
struct dma_heap_allocation_data {
	uint64_t len;
	uint32_t fd;
	uint32_t fd_flags;
	uint64_t heap_flags;
};
#define DMA_HEAP_IOC_MAGIC	'H'
#define DMA_HEAP_IOCTL_ALLOC	_IOWR(DMA_HEAP_IOC_MAGIC, 0x0, \
				      struct dma_heap_allocation_data)
#endif

#ifndef DMA_BUF_BASE
struct dma_buf_sync {
	uint64_t flags;
};
#define DMA_BUF_SYNC_READ	(1ULL << 0)
#define DMA_BUF_SYNC_WRITE	(2ULL << 0)
#define DMA_BUF_SYNC_START	(0ULL << 2)
#define DMA_BUF_SYNC_END	(1ULL << 2)
#define DMA_BUF_BASE		'b'
#define DMA_BUF_IOCTL_SYNC	_IOW(DMA_BUF_BASE, 0, struct dma_buf_sync)
#endif

#define RGA_MMU_FLAG_SRC_DST	0x80000501U

static size_t align_page(size_t sz)
{
	long ps = sysconf(_SC_PAGESIZE);
	size_t page = ps > 0 ? (size_t)ps : 4096;

	return (sz + page - 1) & ~(page - 1);
}

int rk_dmabuf_alloc(struct rk_dmabuf *buf, size_t size, bool cached)
{
	static const char *const cached_heaps[] = {
		"/dev/dma_heap/system-dma32",
		"/dev/dma_heap/cma-dma32",
		"/dev/dma_heap/system-uncached-dma32",
		"/dev/dma_heap/cma-uncached-dma32",
	};
	static const char *const uncached_heaps[] = {
		"/dev/dma_heap/system-uncached-dma32",
		"/dev/dma_heap/cma-uncached-dma32",
		"/dev/dma_heap/system-dma32",
		"/dev/dma_heap/cma-dma32",
	};
	const char *const *heaps = cached ? cached_heaps : uncached_heaps;
	size_t i, alloc_size;

	if (!buf || !size)
		return -EINVAL;

	memset(buf, 0, sizeof(*buf));
	buf->fd = -1;
	alloc_size = align_page(size);

	for (i = 0; i < 4; i++) {
		struct dma_heap_allocation_data data;
		int heap_fd;
		void *virt;

		heap_fd = open(heaps[i], O_RDWR | O_CLOEXEC);
		if (heap_fd < 0)
			continue;

		memset(&data, 0, sizeof(data));
		data.len = alloc_size;
		data.fd_flags = O_RDWR | O_CLOEXEC;

		if (ioctl(heap_fd, DMA_HEAP_IOCTL_ALLOC, &data) < 0) {
			close(heap_fd);
			continue;
		}
		close(heap_fd);

		virt = mmap(NULL, alloc_size, PROT_READ | PROT_WRITE,
			    MAP_SHARED, (int)data.fd, 0);
		if (virt == MAP_FAILED) {
			close((int)data.fd);
			continue;
		}

		buf->fd = (int)data.fd;
		buf->virt = virt;
		buf->size = alloc_size;
		buf->cached = strstr(heaps[i], "uncached") == NULL;
		snprintf(buf->heap_name, sizeof(buf->heap_name), "%s",
			 strrchr(heaps[i], '/') ? strrchr(heaps[i], '/') + 1 : heaps[i]);
		return 0;
	}

	return -ENOENT;
}

void rk_dmabuf_free(struct rk_dmabuf *buf)
{
	if (!buf)
		return;
	if (buf->virt && buf->virt != MAP_FAILED && buf->size)
		munmap(buf->virt, buf->size);
	if (buf->fd >= 0)
		close(buf->fd);
	memset(buf, 0, sizeof(*buf));
	buf->fd = -1;
}

int rk_dmabuf_sync(const struct rk_dmabuf *buf, bool start, bool read, bool write)
{
	struct dma_buf_sync sync;

	if (!buf || buf->fd < 0)
		return -EINVAL;
	if (!buf->cached)
		return 0;

	sync.flags = start ? DMA_BUF_SYNC_START : DMA_BUF_SYNC_END;
	if (read)
		sync.flags |= DMA_BUF_SYNC_READ;
	if (write)
		sync.flags |= DMA_BUF_SYNC_WRITE;

	while (ioctl(buf->fd, DMA_BUF_IOCTL_SYNC, &sync) < 0) {
		if (errno == EINTR)
			continue;
		return -errno;
	}
	return 0;
}

int rk_rga_open(struct rk_rga_ctx **out)
{
	struct rk_rga_ctx *ctx;
	struct rga_version_t ver;
	int fd;

	if (!out)
		return -EINVAL;
	*out = NULL;

	fd = open("/dev/rga", O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return -errno;

	ctx = calloc(1, sizeof(*ctx));
	if (!ctx) {
		close(fd);
		return -ENOMEM;
	}
	ctx->fd = fd;

	memset(&ver, 0, sizeof(ver));
	if (ioctl(fd, RGA_IOC_GET_DRVIER_VERSION, &ver) == 0 && ver.str[0]) {
		snprintf(ctx->version, sizeof(ctx->version), "%.15s",
			 (const char *)ver.str);
	} else {
		char legacy_ver[16];

		memset(legacy_ver, 0, sizeof(legacy_ver));
		if (ioctl(fd, RGA_GET_VERSION, legacy_ver) == 0 && legacy_ver[0])
			snprintf(ctx->version, sizeof(ctx->version), "%.15s", legacy_ver);
		else
			snprintf(ctx->version, sizeof(ctx->version), "unknown");
	}

	*out = ctx;
	return 0;
}

void rk_rga_close(struct rk_rga_ctx *ctx)
{
	if (!ctx)
		return;
	if (ctx->fd >= 0)
		close(ctx->fd);
	free(ctx);
}

static int rga_do_blit(struct rk_rga_ctx *ctx, struct rga_req *req)
{
	int ret;

	do {
		ret = ioctl(ctx->fd, RGA_BLIT_SYNC, req);
	} while (ret < 0 && errno == EINTR);

	return ret < 0 ? -errno : 0;
}

static void fill_src_nv12(struct rga_img_info_t *src, int src_fd,
			  unsigned int src_w, unsigned int src_h,
			  unsigned int hstride, unsigned int vstride)
{
	unsigned int aw = src_w & ~1U;
	unsigned int ah = src_h & ~1U;

	if (aw < 2)
		aw = 2;
	if (ah < 2)
		ah = 2;

	src->yrgb_addr = (uint64_t)(unsigned int)src_fd;
	src->uv_addr = 0;
	src->v_addr = 0;
	src->format = RGA_FORMAT_YCbCr_420_SP;
	src->act_w = (uint16_t)aw;
	src->act_h = (uint16_t)ah;
	src->x_offset = 0;
	src->y_offset = 0;
	src->vir_w = (uint16_t)hstride;
	src->vir_h = (uint16_t)vstride;
	src->rd_mode = RGA_RASTER_MODE;
}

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
				 unsigned int *out_pad_y)
{
	struct rga_req req;
	float scale_w, scale_h, scale;
	unsigned int new_w, new_h, pad_x, pad_y;
	size_t rgb_bytes;
	int ret;

	if (!ctx || ctx->fd < 0 || src_fd < 0 || !dst_buf || dst_buf->fd < 0)
		return -EINVAL;
	if (src_w < 2 || src_h < 2 || dst_w < 4 || dst_h < 4 ||
	    hstride < src_w || vstride < src_h)
		return -EINVAL;

	rgb_bytes = (size_t)dst_w * dst_h * 3;
	if (dst_buf->size < rgb_bytes)
		return -ENOSPC;

	scale_w = (float)dst_w / (float)src_w;
	scale_h = (float)dst_h / (float)src_h;
	scale = scale_w < scale_h ? scale_w : scale_h;

	new_w = (unsigned int)(src_w * scale + 0.5f) & ~1U;
	new_h = (unsigned int)(src_h * scale + 0.5f) & ~1U;
	if (new_w > dst_w)
		new_w = dst_w & ~1U;
	if (new_h > dst_h)
		new_h = dst_h & ~1U;
	if (new_w < 2)
		new_w = 2;
	if (new_h < 2)
		new_h = 2;

	/* Respect RGA2 1/16..16 scale limit */
	if (src_w > new_w * 16U || src_h > new_h * 16U)
		return -ERANGE;

	pad_x = ((dst_w - new_w) / 2) & ~3U;
	pad_y = ((dst_h - new_h) / 2) & ~1U;

	/*
	 * Fill 114 gray border only once per (src_w, src_h); subsequent blits
	 * overwrite the exact inner [pad_x..pad_x+new_w, pad_y..pad_y+new_h] box.
	 */
	if (!cached_src_w || !cached_src_h ||
	    *cached_src_w != src_w || *cached_src_h != src_h) {
		rk_dmabuf_sync(dst_buf, true, false, true);
		memset(dst_buf->virt, 114, rgb_bytes);
		rk_dmabuf_sync(dst_buf, false, false, true);
		if (cached_src_w)
			*cached_src_w = src_w;
		if (cached_src_h)
			*cached_src_h = src_h;
	}

	memset(&req, 0, sizeof(req));
	req.render_mode = RGA_BITBLT_MODE;
	fill_src_nv12(&req.src, src_fd, src_w, src_h, hstride, vstride);

	req.dst.yrgb_addr = (uint64_t)(unsigned int)dst_buf->fd;
	req.dst.format = RGA_FORMAT_RGB_888;
	req.dst.act_w = (uint16_t)new_w;
	req.dst.act_h = (uint16_t)new_h;
	req.dst.x_offset = (uint16_t)pad_x;
	req.dst.y_offset = (uint16_t)pad_y;
	req.dst.vir_w = (uint16_t)dst_w;
	req.dst.vir_h = (uint16_t)dst_h;
	req.dst.rd_mode = RGA_RASTER_MODE;

	req.clip.xmin = 0;
	req.clip.xmax = (uint16_t)(dst_w - 1);
	req.clip.ymin = 0;
	req.clip.ymax = (uint16_t)(dst_h - 1);

	req.yuv2rgb_mode = RGA_Y2R_BT601_LIMIT;
	req.mmu_info.mmu_en = 1;
	req.mmu_info.mmu_flag = RGA_MMU_FLAG_SRC_DST;

	ret = rga_do_blit(ctx, &req);
	if (ret)
		return ret;

	if (out_scale)
		*out_scale = scale;
	if (out_pad_x)
		*out_pad_x = pad_x;
	if (out_pad_y)
		*out_pad_y = pad_y;
	return 0;
}

int rk_rga_nv12_to_rgb_scale(struct rk_rga_ctx *ctx,
			     int src_fd,
			     unsigned int src_w, unsigned int src_h,
			     unsigned int hstride, unsigned int vstride,
			     const struct rk_dmabuf *dst_buf,
			     unsigned int dst_w, unsigned int dst_h)
{
	struct rga_req req;

	if (!ctx || ctx->fd < 0 || src_fd < 0 || !dst_buf || dst_buf->fd < 0)
		return -EINVAL;
	if (src_w < 2 || src_h < 2 || dst_w < 4 || dst_h < 4 ||
	    hstride < src_w || vstride < src_h)
		return -EINVAL;
	if (dst_buf->size < (size_t)dst_w * dst_h * 3)
		return -ENOSPC;
	if (src_w > dst_w * 16U || src_h > dst_h * 16U)
		return -ERANGE;

	memset(&req, 0, sizeof(req));
	req.render_mode = RGA_BITBLT_MODE;
	fill_src_nv12(&req.src, src_fd, src_w, src_h, hstride, vstride);

	req.dst.yrgb_addr = (uint64_t)(unsigned int)dst_buf->fd;
	req.dst.format = RGA_FORMAT_RGB_888;
	req.dst.act_w = (uint16_t)dst_w;
	req.dst.act_h = (uint16_t)dst_h;
	req.dst.x_offset = 0;
	req.dst.y_offset = 0;
	req.dst.vir_w = (uint16_t)dst_w;
	req.dst.vir_h = (uint16_t)dst_h;
	req.dst.rd_mode = RGA_RASTER_MODE;

	req.clip.xmin = 0;
	req.clip.xmax = (uint16_t)(dst_w - 1);
	req.clip.ymin = 0;
	req.clip.ymax = (uint16_t)(dst_h - 1);

	req.yuv2rgb_mode = RGA_Y2R_BT601_LIMIT;
	req.mmu_info.mmu_en = 1;
	req.mmu_info.mmu_flag = RGA_MMU_FLAG_SRC_DST;

	return rga_do_blit(ctx, &req);
}

int rk_rga_nv12_to_luma(struct rk_rga_ctx *ctx,
			int src_fd,
			unsigned int src_w, unsigned int src_h,
			unsigned int hstride, unsigned int vstride,
			const struct rk_dmabuf *dst_buf,
			unsigned int dst_w, unsigned int dst_h)
{
	struct rga_req req;
	int ret;

	if (!ctx || ctx->fd < 0 || src_fd < 0 || !dst_buf || dst_buf->fd < 0)
		return -EINVAL;
	if (src_w < 2 || src_h < 2 || dst_w < 4 || dst_h < 4 ||
	    (dst_w & 3U) || (dst_h & 1U) ||
	    hstride < src_w || vstride < src_h)
		return -EINVAL;
	if (src_w > dst_w * 16U || src_h > dst_h * 16U)
		return -ERANGE;

	memset(&req, 0, sizeof(req));
	req.render_mode = RGA_BITBLT_MODE;
	fill_src_nv12(&req.src, src_fd, src_w, src_h, hstride, vstride);

	req.dst.yrgb_addr = (uint64_t)(unsigned int)dst_buf->fd;
	req.dst.act_w = (uint16_t)dst_w;
	req.dst.act_h = (uint16_t)dst_h;
	req.dst.x_offset = 0;
	req.dst.y_offset = 0;
	req.dst.vir_w = (uint16_t)dst_w;
	req.dst.vir_h = (uint16_t)dst_h;
	req.dst.rd_mode = RGA_RASTER_MODE;

	req.clip.xmin = 0;
	req.clip.xmax = (uint16_t)(dst_w - 1);
	req.clip.ymin = 0;
	req.clip.ymax = (uint16_t)(dst_h - 1);

	req.yuv2rgb_mode = 0;
	req.mmu_info.mmu_en = 1;
	req.mmu_info.mmu_flag = RGA_MMU_FLAG_SRC_DST;

	if (!ctx->y400_unsupported && dst_buf->size >= (size_t)dst_w * dst_h) {
		req.dst.format = RGA_FORMAT_YCbCr_400;
		ret = rga_do_blit(ctx, &req);
		if (!ret)
			return 0;
		ctx->y400_unsupported = true;
	}

	if (dst_buf->size < (size_t)dst_w * dst_h * 3 / 2)
		return -ENOSPC;

	req.dst.format = RGA_FORMAT_YCbCr_420_SP;
	return rga_do_blit(ctx, &req);
}
