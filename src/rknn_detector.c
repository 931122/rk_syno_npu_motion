#define _GNU_SOURCE

#include "rknn_detector.h"
#include "rk_rga.h"

#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <rknn_api.h>

#define YOLOV5_ANCHORS_PER_HEAD 3
#define YOLOV5_PROP_BOX_SIZE (5 + RKNN_NUM_COCO_CLASSES)
#define MAX_CANDIDATES 256

static const char *const coco_labels[RKNN_NUM_COCO_CLASSES] = {
	"person", "bicycle", "car", "motorcycle", "airplane",
	"bus", "train", "truck", "boat", "traffic light",
	"fire hydrant", "stop sign", "parking meter", "bench", "bird",
	"cat", "dog", "horse", "sheep", "cow",
	"elephant", "bear", "zebra", "giraffe", "backpack",
	"umbrella", "handbag", "tie", "suitcase", "frisbee",
	"skis", "snowboard", "sports ball", "kite", "baseball bat",
	"baseball glove", "skateboard", "surfboard", "tennis racket", "bottle",
	"wine glass", "cup", "fork", "knife", "spoon",
	"bowl", "banana", "apple", "sandwich", "orange",
	"broccoli", "carrot", "hot dog", "pizza", "donut",
	"cake", "chair", "couch", "potted plant", "bed",
	"dining table", "toilet", "tv", "laptop", "mouse",
	"remote", "keyboard", "cell phone", "microwave", "oven",
	"toaster", "sink", "refrigerator", "book", "clock",
	"vase", "scissors", "teddy bear", "hair drier", "toothbrush"
};

static const int yolov5_anchors[3][6] = {
	{ 10, 13, 16, 30, 33, 23 },
	{ 30, 61, 62, 45, 59, 119 },
	{ 116, 90, 156, 198, 373, 326 },
};

static const int yolov5_strides[3] = { 8, 16, 32 };

typedef int (*fn_rknn_init)(rknn_context *, void *, uint32_t, uint32_t, rknn_init_extend *);
typedef int (*fn_rknn_destroy)(rknn_context);
typedef int (*fn_rknn_query)(rknn_context, rknn_query_cmd, void *, uint32_t);
typedef int (*fn_rknn_inputs_set)(rknn_context, uint32_t, rknn_input[]);
typedef int (*fn_rknn_run)(rknn_context, rknn_run_extend *);
typedef int (*fn_rknn_outputs_get)(rknn_context, uint32_t, rknn_output[], rknn_output_extend *);
typedef int (*fn_rknn_outputs_release)(rknn_context, uint32_t, rknn_output[]);
typedef rknn_tensor_mem *(*fn_rknn_create_mem_from_fd)(rknn_context, int32_t, void *, uint32_t, int32_t);
typedef int (*fn_rknn_destroy_mem)(rknn_context, rknn_tensor_mem *);
typedef int (*fn_rknn_set_io_mem)(rknn_context, rknn_tensor_mem *, rknn_tensor_attr *);

struct rknn_api_syms {
	void *dl;
	fn_rknn_init init;
	fn_rknn_destroy destroy;
	fn_rknn_query query;
	fn_rknn_inputs_set inputs_set;
	fn_rknn_run run;
	fn_rknn_outputs_get outputs_get;
	fn_rknn_outputs_release outputs_release;
	fn_rknn_create_mem_from_fd create_mem_from_fd;
	fn_rknn_destroy_mem destroy_mem;
	fn_rknn_set_io_mem set_io_mem;
};

struct rknn_detector {
	struct rknn_api_syms api;
	rknn_context ctx;
	rknn_input_output_num io_num;
	rknn_tensor_attr input_attr;
	rknn_tensor_attr output_attrs[3];
	unsigned int in_w;
	unsigned int in_h;
	unsigned int in_c;
	uint8_t *rgb_buf;
	size_t rgb_buf_size;
	struct rk_rga_ctx *rga;
	struct rk_dmabuf rgb_dmabuf;
	rknn_tensor_mem *input_mem;
	unsigned int rga_src_w;
	unsigned int rga_src_h;
	bool zero_copy;
	bool rga_failed_logged;
	bool class_mask[RKNN_NUM_COCO_CLASSES];
	float conf_threshold;
	float nms_threshold;
	bool want_float;
	bool verbose;
};

struct box_cand {
	float x1;
	float y1;
	float x2;
	float y2;
	float score;
	int class_id;
	bool suppressed;
};

const char *rknn_coco_label(int class_id)
{
	if (class_id < 0 || class_id >= RKNN_NUM_COCO_CLASSES)
		return "unknown";
	return coco_labels[class_id];
}

static uint8_t clamp_u8(int v)
{
	if (v < 0)
		return 0;
	if (v > 255)
		return 255;
	return (uint8_t)v;
}

static int32_t clamp_i32(float v, int32_t lo, int32_t hi)
{
	if (v < (float)lo)
		return lo;
	if (v > (float)hi)
		return hi;
	return (int32_t)v;
}

static int8_t qnt_f32_to_i8(float f32, int32_t zp, float scale)
{
	float dst = (f32 / scale) + (float)zp;
	return (int8_t)clamp_i32(dst, -128, 127);
}

static float deqnt_i8_to_f32(int8_t qnt, int32_t zp, float scale)
{
	return ((float)qnt - (float)zp) * scale;
}

static double monotonic_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
}

static int load_rknn_api(struct rknn_api_syms *api, const char *lib_path)
{
	char exe_lib[PATH_MAX];
	char parent_lib[PATH_MAX];
	const char *candidates[8];
	int nr = 0, i;
	ssize_t len;

	memset(api, 0, sizeof(*api));
	if (lib_path && *lib_path)
		candidates[nr++] = lib_path;

	len = readlink("/proc/self/exe", exe_lib, sizeof(exe_lib) - 1);
	if (len > 0) {
		char *slash;

		exe_lib[len] = '\0';
		slash = strrchr(exe_lib, '/');
		if (slash) {
			*slash = '\0';
			if (snprintf(parent_lib, sizeof(parent_lib),
				     "%s/../lib/librknnrt.so", exe_lib) <
			    (int)sizeof(parent_lib))
				candidates[nr++] = parent_lib;
			if (strlen(exe_lib) + 20 < sizeof(exe_lib)) {
				strcat(exe_lib, "/lib/librknnrt.so");
				candidates[nr++] = exe_lib;
			}
		}
	}
	candidates[nr++] = "/var/packages/RKNPUMotion/target/lib/librknnrt.so";
	candidates[nr++] = "/usr/local/ss_mpp_motiond/lib/librknnrt.so";
	candidates[nr++] = "/usr/local/lib/librknnrt.so";
	candidates[nr++] = "librknnrt.so";

	for (i = 0; i < nr; i++) {
		api->dl = dlopen(candidates[i], RTLD_NOW | RTLD_LOCAL);
		if (api->dl)
			break;
	}
	if (!api->dl) {
		fprintf(stderr, "rknn: failed to load librknnrt.so: %s\n",
			dlerror());
		return -ENOENT;
	}

#define LOAD_SYM(field, sym) do { \
	api->field = (fn_##sym)dlsym(api->dl, #sym); \
	if (!api->field) { \
		fprintf(stderr, "rknn: missing symbol %s\n", #sym); \
		dlclose(api->dl); \
		api->dl = NULL; \
		return -ENOSYS; \
	} \
} while (0)

	LOAD_SYM(init, rknn_init);
	LOAD_SYM(destroy, rknn_destroy);
	LOAD_SYM(query, rknn_query);
	LOAD_SYM(inputs_set, rknn_inputs_set);
	LOAD_SYM(run, rknn_run);
	LOAD_SYM(outputs_get, rknn_outputs_get);
	LOAD_SYM(outputs_release, rknn_outputs_release);
#undef LOAD_SYM

	/* Optional zero-copy API symbols */
	api->create_mem_from_fd = (fn_rknn_create_mem_from_fd)dlsym(api->dl, "rknn_create_mem_from_fd");
	api->destroy_mem = (fn_rknn_destroy_mem)dlsym(api->dl, "rknn_destroy_mem");
	api->set_io_mem = (fn_rknn_set_io_mem)dlsym(api->dl, "rknn_set_io_mem");

	return 0;
}

static int parse_class_mask(const char *spec, bool mask[RKNN_NUM_COCO_CLASSES])
{
	char *copy, *tok, *save = NULL;
	int i, enabled = 0;

	memset(mask, 0, sizeof(bool) * RKNN_NUM_COCO_CLASSES);

	if (!spec || !*spec) {
		/* Default security-relevant targets: person, vehicles, pets */
		static const int defaults[] = { 0, 1, 2, 3, 5, 7, 15, 16 };
		for (i = 0; i < (int)(sizeof(defaults) / sizeof(defaults[0])); i++)
			mask[defaults[i]] = true;
		return 0;
	}

	if (!strcasecmp(spec, "all")) {
		for (i = 0; i < RKNN_NUM_COCO_CLASSES; i++)
			mask[i] = true;
		return 0;
	}

	copy = strdup(spec);
	if (!copy)
		return -ENOMEM;

	for (tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
		char *end;
		long id;

		while (isspace((unsigned char)*tok))
			tok++;
		end = tok + strlen(tok);
		while (end > tok && isspace((unsigned char)end[-1]))
			*--end = '\0';
		if (!*tok)
			continue;

		errno = 0;
		id = strtol(tok, &end, 10);
		if (!errno && end != tok && !*end &&
		    id >= 0 && id < RKNN_NUM_COCO_CLASSES) {
			mask[id] = true;
			enabled++;
			continue;
		}

		for (i = 0; i < RKNN_NUM_COCO_CLASSES; i++) {
			if (!strcasecmp(tok, coco_labels[i])) {
				mask[i] = true;
				enabled++;
				break;
			}
		}
	}

	free(copy);
	return enabled > 0 ? 0 : -EINVAL;
}

static void *read_entire_file(const char *path, size_t *out_size)
{
	FILE *fp;
	long sz;
	void *buf;

	fp = fopen(path, "rb");
	if (!fp)
		return NULL;
	if (fseek(fp, 0, SEEK_END) < 0) {
		fclose(fp);
		return NULL;
	}
	sz = ftell(fp);
	if (sz <= 0 || fseek(fp, 0, SEEK_SET) < 0) {
		fclose(fp);
		return NULL;
	}
	buf = malloc((size_t)sz);
	if (!buf) {
		fclose(fp);
		return NULL;
	}
	if (fread(buf, 1, (size_t)sz, fp) != (size_t)sz) {
		free(buf);
		fclose(fp);
		return NULL;
	}
	fclose(fp);
	*out_size = (size_t)sz;
	return buf;
}

int rknn_detector_init(struct rknn_detector **out,
		       const struct rknn_detector_config *cfg)
{
	struct rknn_detector *det;
	void *model_data = NULL;
	size_t model_size = 0;
	rknn_sdk_version sdk_ver;
	int ret;
	uint32_t i;

	if (!out || !cfg || !cfg->model_path || !*cfg->model_path)
		return -EINVAL;

	det = calloc(1, sizeof(*det));
	if (!det)
		return -ENOMEM;

	det->conf_threshold = cfg->conf_threshold > 0.0f ? cfg->conf_threshold : 0.45f;
	det->nms_threshold = cfg->nms_threshold > 0.0f ? cfg->nms_threshold : 0.45f;
	det->verbose = cfg->verbose;

	ret = parse_class_mask(cfg->classes_spec, det->class_mask);
	if (ret) {
		fprintf(stderr, "rknn: invalid --classes spec '%s'\n",
			cfg->classes_spec ? cfg->classes_spec : "");
		free(det);
		return ret;
	}

	ret = load_rknn_api(&det->api, cfg->lib_path);
	if (ret) {
		free(det);
		return ret;
	}

	model_data = read_entire_file(cfg->model_path, &model_size);
	if (!model_data) {
		fprintf(stderr, "rknn: failed to read model %s: %s\n",
			cfg->model_path, strerror(errno));
		dlclose(det->api.dl);
		free(det);
		return -ENOENT;
	}

	ret = det->api.init(&det->ctx, model_data, (uint32_t)model_size, 0, NULL);
	free(model_data);
	if (ret < 0) {
		fprintf(stderr, "rknn: rknn_init failed (%d)\n", ret);
		dlclose(det->api.dl);
		free(det);
		return -EIO;
	}

	memset(&sdk_ver, 0, sizeof(sdk_ver));
	if (det->api.query(det->ctx, RKNN_QUERY_SDK_VERSION,
			   &sdk_ver, sizeof(sdk_ver)) == 0) {
		printf("rknn: api=%s drv=%s\n",
		       sdk_ver.api_version, sdk_ver.drv_version);
	}

	ret = det->api.query(det->ctx, RKNN_QUERY_IN_OUT_NUM,
			     &det->io_num, sizeof(det->io_num));
	if (ret < 0 || det->io_num.n_input < 1 || det->io_num.n_output != 3) {
		fprintf(stderr, "rknn: expected 1 input and 3 YOLOv5 outputs, got in=%u out=%u\n",
			det->io_num.n_input, det->io_num.n_output);
		rknn_detector_destroy(det);
		return -ENOTSUP;
	}

	det->input_attr.index = 0;
	ret = det->api.query(det->ctx, RKNN_QUERY_INPUT_ATTR,
			     &det->input_attr, sizeof(det->input_attr));
	if (ret < 0) {
		fprintf(stderr, "rknn: failed to query input attr (%d)\n", ret);
		rknn_detector_destroy(det);
		return -EIO;
	}

	if (det->input_attr.fmt == RKNN_TENSOR_NCHW) {
		det->in_c = det->input_attr.dims[1];
		det->in_h = det->input_attr.dims[2];
		det->in_w = det->input_attr.dims[3];
	} else {
		det->in_h = det->input_attr.dims[1];
		det->in_w = det->input_attr.dims[2];
		det->in_c = det->input_attr.dims[3];
	}
	if (det->in_c != 3 || !det->in_w || !det->in_h ||
	    (det->in_w % 32) != 0 || (det->in_h % 32) != 0) {
		fprintf(stderr, "rknn: unsupported input dims %ux%ux%u\n",
			det->in_w, det->in_h, det->in_c);
		rknn_detector_destroy(det);
		return -ENOTSUP;
	}

	det->want_float = false;
	for (i = 0; i < 3; i++) {
		det->output_attrs[i].index = i;
		ret = det->api.query(det->ctx, RKNN_QUERY_OUTPUT_ATTR,
				     &det->output_attrs[i],
				     sizeof(det->output_attrs[i]));
		if (ret < 0) {
			fprintf(stderr, "rknn: failed to query output %u attr (%d)\n",
				i, ret);
			rknn_detector_destroy(det);
			return -EIO;
		}
		if (det->output_attrs[i].type != RKNN_TENSOR_INT8 ||
		    det->output_attrs[i].qnt_type != RKNN_TENSOR_QNT_AFFINE_ASYMMETRIC)
			det->want_float = true;
	}

	det->rgb_buf_size = (size_t)det->in_w * det->in_h * 3;
	det->rgb_dmabuf.fd = -1;
	det->rgb_buf = malloc(det->rgb_buf_size);
	if (!det->rgb_buf) {
		rknn_detector_destroy(det);
		return -ENOMEM;
	}

	if (!cfg->disable_rga && rk_rga_open(&det->rga) == 0) {
		bool zc_ok = false;

		if (det->api.create_mem_from_fd &&
		    det->api.destroy_mem &&
		    det->api.set_io_mem) {
			rknn_tensor_attr io_attr = det->input_attr;

			io_attr.index = 0;
			io_attr.type = RKNN_TENSOR_UINT8;
			io_attr.fmt = RKNN_TENSOR_NHWC;
			io_attr.pass_through = 0;

			if (rk_dmabuf_alloc(&det->rgb_dmabuf,
					    det->rgb_buf_size, false) == 0) {
				det->input_mem = det->api.create_mem_from_fd(
					det->ctx, det->rgb_dmabuf.fd,
					det->rgb_dmabuf.virt,
					(uint32_t)det->rgb_buf_size, 0);
				if (det->input_mem &&
				    det->api.set_io_mem(det->ctx, det->input_mem,
							&io_attr) == 0) {
					det->zero_copy = true;
					zc_ok = true;
				} else {
					if (det->input_mem) {
						det->api.destroy_mem(det->ctx,
								     det->input_mem);
						det->input_mem = NULL;
					}
					rk_dmabuf_free(&det->rgb_dmabuf);
				}
			}
		}

		if (!zc_ok) {
			if (rk_dmabuf_alloc(&det->rgb_dmabuf,
					    det->rgb_buf_size, true) != 0) {
				rk_rga_close(det->rga);
				det->rga = NULL;
			}
		}
	}

	if (det->rga && det->rgb_dmabuf.fd >= 0) {
		printf("rknn: model=%s input=%ux%ux%u mode=%s conf=%.2f nms=%.2f preproc=rga2(%s,%s,%s)\n",
		       cfg->model_path, det->in_w, det->in_h, det->in_c,
		       det->want_float ? "fp32" : "int8",
		       det->conf_threshold, det->nms_threshold,
		       det->rga->version, det->rgb_dmabuf.heap_name,
		       det->zero_copy ? "zero-copy" : "inputs-set");
	} else {
		printf("rknn: model=%s input=%ux%ux%u mode=%s conf=%.2f nms=%.2f preproc=cpu\n",
		       cfg->model_path, det->in_w, det->in_h, det->in_c,
		       det->want_float ? "fp32" : "int8",
		       det->conf_threshold, det->nms_threshold);
	}

	*out = det;
	return 0;
}

void rknn_detector_destroy(struct rknn_detector *det)
{
	if (!det)
		return;
	if (det->input_mem && det->ctx && det->api.destroy_mem)
		det->api.destroy_mem(det->ctx, det->input_mem);
	rk_dmabuf_free(&det->rgb_dmabuf);
	rk_rga_close(det->rga);
	free(det->rgb_buf);
	if (det->ctx && det->api.destroy)
		det->api.destroy(det->ctx);
	if (det->api.dl)
		dlclose(det->api.dl);
	free(det);
}

struct rk_rga_ctx *rknn_detector_rga_ctx(struct rknn_detector *det)
{
	return det ? det->rga : NULL;
}

bool rknn_detector_is_zero_copy(const struct rknn_detector *det)
{
	return det ? det->zero_copy : false;
}

void rknn_detector_set_conf(struct rknn_detector *det, float conf_threshold)
{
	if (!det)
		return;
	if (conf_threshold > 0.05f && conf_threshold < 0.99f)
		det->conf_threshold = conf_threshold;
}

static void nv12_to_rgb_letterbox(const uint8_t *nv12,
				  unsigned int src_w, unsigned int src_h,
				  unsigned int hstride, unsigned int vstride,
				  uint8_t *dst_rgb,
				  unsigned int dst_w, unsigned int dst_h,
				  float *out_scale,
				  unsigned int *out_pad_x,
				  unsigned int *out_pad_y)
{
	const uint8_t *y_plane = nv12;
	const uint8_t *uv_plane = nv12 + (size_t)hstride * vstride;
	float scale_w = (float)dst_w / (float)src_w;
	float scale_h = (float)dst_h / (float)src_h;
	float scale = scale_w < scale_h ? scale_w : scale_h;
	unsigned int new_w = (unsigned int)(src_w * scale + 0.5f);
	unsigned int new_h = (unsigned int)(src_h * scale + 0.5f);
	unsigned int pad_x, pad_y, dy, dx;

	if (new_w > dst_w)
		new_w = dst_w;
	if (new_h > dst_h)
		new_h = dst_h;
	if (!new_w)
		new_w = 1;
	if (!new_h)
		new_h = 1;

	pad_x = (dst_w - new_w) / 2;
	pad_y = (dst_h - new_h) / 2;

	memset(dst_rgb, 114, (size_t)dst_w * dst_h * 3);

	for (dy = 0; dy < new_h; dy++) {
		unsigned int sy = (unsigned int)(((uint64_t)dy * src_h) / new_h);
		const uint8_t *y_row;
		const uint8_t *uv_row;
		uint8_t *dst_row;

		if (sy >= src_h)
			sy = src_h - 1;
		y_row = y_plane + (size_t)sy * hstride;
		uv_row = uv_plane + (size_t)(sy >> 1) * hstride;
		dst_row = dst_rgb + ((size_t)(dy + pad_y) * dst_w + pad_x) * 3;

		for (dx = 0; dx < new_w; dx++) {
			unsigned int sx = (unsigned int)(((uint64_t)dx * src_w) / new_w);
			unsigned int uv_x;
			int c, d, e;

			if (sx >= src_w)
				sx = src_w - 1;
			uv_x = sx & ~1U;

			c = (int)y_row[sx] - 16;
			d = (int)uv_row[uv_x] - 128;
			e = (int)uv_row[uv_x + 1] - 128;

			dst_row[dx * 3 + 0] = clamp_u8((298 * c + 409 * e + 128) >> 8);
			dst_row[dx * 3 + 1] = clamp_u8((298 * c - 100 * d - 208 * e + 128) >> 8);
			dst_row[dx * 3 + 2] = clamp_u8((298 * c + 516 * d + 128) >> 8);
		}
	}

	*out_scale = scale;
	*out_pad_x = pad_x;
	*out_pad_y = pad_y;
}

static void decode_head_i8(const int8_t *input, const int *anchor,
			   int grid_h, int grid_w, int stride,
			   float threshold, int32_t zp, float scale,
			   const bool class_mask[RKNN_NUM_COCO_CLASSES],
			   struct box_cand *cands, unsigned int *nr_cands)
{
	int grid_len = grid_h * grid_w;
	int8_t thres_i8 = qnt_f32_to_i8(threshold, zp, scale);
	int a, i, j, k;

	for (a = 0; a < YOLOV5_ANCHORS_PER_HEAD; a++) {
		for (i = 0; i < grid_h; i++) {
			for (j = 0; j < grid_w; j++) {
				int idx = i * grid_w + j;
				int8_t obj_i8 = input[(YOLOV5_PROP_BOX_SIZE * a + 4) * grid_len + idx];

				if (obj_i8 < thres_i8)
					continue;

				const int8_t *in_ptr = input + (YOLOV5_PROP_BOX_SIZE * a) * grid_len + idx;
				int8_t max_cls_i8 = -128;
				int max_cls = -1;

				for (k = 0; k < RKNN_NUM_COCO_CLASSES; k++) {
					int8_t p;

					if (!class_mask[k])
						continue;
					p = in_ptr[(5 + k) * grid_len];
					if (p > max_cls_i8) {
						max_cls_i8 = p;
						max_cls = k;
					}
				}
				if (max_cls < 0 || max_cls_i8 < thres_i8)
					continue;

				float obj_prob = deqnt_i8_to_f32(obj_i8, zp, scale);
				float cls_prob = deqnt_i8_to_f32(max_cls_i8, zp, scale);
				float score = obj_prob * cls_prob;
				if (score < threshold)
					continue;
				if (*nr_cands >= MAX_CANDIDATES)
					return;

				float bx = (deqnt_i8_to_f32(in_ptr[0], zp, scale) * 2.0f - 0.5f + (float)j) * (float)stride;
				float by = (deqnt_i8_to_f32(in_ptr[grid_len], zp, scale) * 2.0f - 0.5f + (float)i) * (float)stride;
				float bw = deqnt_i8_to_f32(in_ptr[2 * grid_len], zp, scale) * 2.0f;
				float bh = deqnt_i8_to_f32(in_ptr[3 * grid_len], zp, scale) * 2.0f;
				bw = bw * bw * (float)anchor[a * 2];
				bh = bh * bh * (float)anchor[a * 2 + 1];

				struct box_cand *c = &cands[(*nr_cands)++];
				c->x1 = bx - bw * 0.5f;
				c->y1 = by - bh * 0.5f;
				c->x2 = bx + bw * 0.5f;
				c->y2 = by + bh * 0.5f;
				c->score = score;
				c->class_id = max_cls;
				c->suppressed = false;
			}
		}
	}
}

static void decode_head_f32(const float *input, const int *anchor,
			    int grid_h, int grid_w, int stride,
			    float threshold,
			    const bool class_mask[RKNN_NUM_COCO_CLASSES],
			    struct box_cand *cands, unsigned int *nr_cands)
{
	int grid_len = grid_h * grid_w;
	int a, i, j, k;

	for (a = 0; a < YOLOV5_ANCHORS_PER_HEAD; a++) {
		for (i = 0; i < grid_h; i++) {
			for (j = 0; j < grid_w; j++) {
				int idx = i * grid_w + j;
				float obj_prob = input[(YOLOV5_PROP_BOX_SIZE * a + 4) * grid_len + idx];

				if (obj_prob < threshold)
					continue;

				const float *in_ptr = input + (YOLOV5_PROP_BOX_SIZE * a) * grid_len + idx;
				float max_cls_p = -1.0f;
				int max_cls = -1;

				for (k = 0; k < RKNN_NUM_COCO_CLASSES; k++) {
					float p;

					if (!class_mask[k])
						continue;
					p = in_ptr[(5 + k) * grid_len];
					if (p > max_cls_p) {
						max_cls_p = p;
						max_cls = k;
					}
				}
				if (max_cls < 0)
					continue;

				float score = obj_prob * max_cls_p;
				if (score < threshold)
					continue;
				if (*nr_cands >= MAX_CANDIDATES)
					return;

				float bx = (in_ptr[0] * 2.0f - 0.5f + (float)j) * (float)stride;
				float by = (in_ptr[grid_len] * 2.0f - 0.5f + (float)i) * (float)stride;
				float bw = in_ptr[2 * grid_len] * 2.0f;
				float bh = in_ptr[3 * grid_len] * 2.0f;
				bw = bw * bw * (float)anchor[a * 2];
				bh = bh * bh * (float)anchor[a * 2 + 1];

				struct box_cand *c = &cands[(*nr_cands)++];
				c->x1 = bx - bw * 0.5f;
				c->y1 = by - bh * 0.5f;
				c->x2 = bx + bw * 0.5f;
				c->y2 = by + bh * 0.5f;
				c->score = score;
				c->class_id = max_cls;
				c->suppressed = false;
			}
		}
	}
}

static int cmp_cand_desc(const void *a, const void *b)
{
	const struct box_cand *ca = a;
	const struct box_cand *cb = b;

	if (ca->score > cb->score)
		return -1;
	if (ca->score < cb->score)
		return 1;
	return 0;
}

static float box_iou(const struct box_cand *a, const struct box_cand *b)
{
	float ix1 = a->x1 > b->x1 ? a->x1 : b->x1;
	float iy1 = a->y1 > b->y1 ? a->y1 : b->y1;
	float ix2 = a->x2 < b->x2 ? a->x2 : b->x2;
	float iy2 = a->y2 < b->y2 ? a->y2 : b->y2;
	float iw = ix2 - ix1;
	float ih = iy2 - iy1;
	float inter, area_a, area_b, uni;

	if (iw <= 0.0f || ih <= 0.0f)
		return 0.0f;
	inter = iw * ih;
	area_a = (a->x2 - a->x1) * (a->y2 - a->y1);
	area_b = (b->x2 - b->x1) * (b->y2 - b->y1);
	uni = area_a + area_b - inter;
	return uni > 0.0f ? inter / uni : 0.0f;
}

int rknn_detector_detect_nv12_dmabuf(struct rknn_detector *det,
				     int src_fd,
				     const uint8_t *nv12,
				     unsigned int width, unsigned int height,
				     unsigned int hstride, unsigned int vstride,
				     struct rknn_detection *results,
				     unsigned int max_results,
				     unsigned int *nr_results,
				     struct rknn_detect_timing *timing)
{
	rknn_input inputs[1];
	rknn_output outputs[3];
	struct box_cand cands[MAX_CANDIDATES];
	unsigned int nr_cands = 0, out_n = 0;
	unsigned int pad_x = 0, pad_y = 0;
	float scale = 1.0f;
	double t0, t1, t2;
	bool used_rga = false;
	int ret;
	unsigned int i, j;

	if (!det || (!nv12 && src_fd < 0) || !results || !nr_results)
		return -EINVAL;
	*nr_results = 0;

	t0 = monotonic_ms();

	if (det->rga && det->rgb_dmabuf.fd >= 0 && src_fd >= 0) {
		ret = rk_rga_nv12_to_rgb_letterbox(det->rga, src_fd,
						   width, height,
						   hstride, vstride,
						   &det->rgb_dmabuf,
						   det->in_w, det->in_h,
						   &det->rga_src_w,
						   &det->rga_src_h,
						   &scale, &pad_x, &pad_y);
		if (ret == 0) {
			used_rga = true;
		} else if (!det->rga_failed_logged) {
			det->rga_failed_logged = true;
			fprintf(stderr,
				"rga2: nv12->rgb blit failed (%d), falling back to CPU\n",
				ret);
		}
	}

	if (!used_rga) {
		if (!nv12)
			return -EINVAL;
		if (det->zero_copy && det->rgb_dmabuf.virt) {
			rk_dmabuf_sync(&det->rgb_dmabuf, true, false, true);
			nv12_to_rgb_letterbox(nv12, width, height, hstride, vstride,
					      (uint8_t *)det->rgb_dmabuf.virt,
					      det->in_w, det->in_h,
					      &scale, &pad_x, &pad_y);
			rk_dmabuf_sync(&det->rgb_dmabuf, false, false, true);
			det->rga_src_w = 0;
			det->rga_src_h = 0;
		} else {
			nv12_to_rgb_letterbox(nv12, width, height, hstride, vstride,
					      det->rgb_buf, det->in_w, det->in_h,
					      &scale, &pad_x, &pad_y);
		}
	}

	t1 = monotonic_ms();

	if (!det->zero_copy) {
		memset(inputs, 0, sizeof(inputs));
		inputs[0].index = 0;
		inputs[0].type = RKNN_TENSOR_UINT8;
		inputs[0].size = (uint32_t)det->rgb_buf_size;
		inputs[0].fmt = RKNN_TENSOR_NHWC;
		inputs[0].pass_through = 0;

		if (used_rga) {
			rk_dmabuf_sync(&det->rgb_dmabuf, true, true, false);
			inputs[0].buf = det->rgb_dmabuf.virt;
			ret = det->api.inputs_set(det->ctx, 1, inputs);
			rk_dmabuf_sync(&det->rgb_dmabuf, false, true, false);
		} else {
			inputs[0].buf = det->rgb_buf;
			ret = det->api.inputs_set(det->ctx, 1, inputs);
		}
		if (ret < 0)
			return -EIO;
	}

	ret = det->api.run(det->ctx, NULL);
	if (ret < 0)
		return -EIO;

	memset(outputs, 0, sizeof(outputs));
	for (i = 0; i < 3; i++)
		outputs[i].want_float = det->want_float ? 1 : 0;

	ret = det->api.outputs_get(det->ctx, 3, outputs, NULL);
	if (ret < 0)
		return -EIO;

	for (i = 0; i < 3; i++) {
		int stride = yolov5_strides[i];
		int gh = (int)det->in_h / stride;
		int gw = (int)det->in_w / stride;

		if (det->want_float) {
			decode_head_f32((const float *)outputs[i].buf,
					yolov5_anchors[i], gh, gw, stride,
					det->conf_threshold, det->class_mask,
					cands, &nr_cands);
		} else {
			decode_head_i8((const int8_t *)outputs[i].buf,
				       yolov5_anchors[i], gh, gw, stride,
				       det->conf_threshold,
				       det->output_attrs[i].zp,
				       det->output_attrs[i].scale,
				       det->class_mask, cands, &nr_cands);
		}
	}

	det->api.outputs_release(det->ctx, 3, outputs);

	if (nr_cands > 1)
		qsort(cands, nr_cands, sizeof(cands[0]), cmp_cand_desc);

	for (i = 0; i < nr_cands && out_n < max_results; i++) {
		if (cands[i].suppressed)
			continue;
		for (j = i + 1; j < nr_cands; j++) {
			if (cands[j].suppressed)
				continue;
			if (cands[j].class_id != cands[i].class_id)
				continue;
			if (box_iou(&cands[i], &cands[j]) > det->nms_threshold)
				cands[j].suppressed = true;
		}

		struct rknn_detection *r = &results[out_n++];
		r->class_id = cands[i].class_id;
		r->label = rknn_coco_label(cands[i].class_id);
		r->score = cands[i].score;
		r->x1 = clamp_i32((cands[i].x1 - (float)pad_x) / scale, 0, (int32_t)width);
		r->y1 = clamp_i32((cands[i].y1 - (float)pad_y) / scale, 0, (int32_t)height);
		r->x2 = clamp_i32((cands[i].x2 - (float)pad_x) / scale, 0, (int32_t)width);
		r->y2 = clamp_i32((cands[i].y2 - (float)pad_y) / scale, 0, (int32_t)height);
	}

	t2 = monotonic_ms();
	if (timing) {
		timing->pre_ms = t1 - t0;
		timing->npu_ms = t2 - t1;
		timing->total_ms = t2 - t0;
		timing->used_rga = used_rga;
		timing->zero_copy = det->zero_copy;
	}
	*nr_results = out_n;
	return 0;
}

int rknn_detector_detect_nv12(struct rknn_detector *det,
			      const uint8_t *nv12,
			      unsigned int width, unsigned int height,
			      unsigned int hstride, unsigned int vstride,
			      struct rknn_detection *results,
			      unsigned int max_results,
			      unsigned int *nr_results,
			      double *infer_ms)
{
	struct rknn_detect_timing timing;
	int ret;

	memset(&timing, 0, sizeof(timing));
	ret = rknn_detector_detect_nv12_dmabuf(det, -1, nv12,
					       width, height,
					       hstride, vstride,
					       results, max_results,
					       nr_results, &timing);
	if (!ret && infer_ms)
		*infer_ms = timing.total_ms;
	return ret;
}

void rknn_detector_format_summary(const struct rknn_detection *results,
				  unsigned int nr_results,
				  char *buf, size_t buf_len)
{
	size_t off = 0;
	unsigned int i;

	if (!buf || !buf_len)
		return;
	buf[0] = '\0';
	if (!nr_results)
		return;

	off = (size_t)snprintf(buf, buf_len, "rknpu:");
	for (i = 0; i < nr_results && i < 4 && off + 1 < buf_len; i++) {
		int n = snprintf(buf + off, buf_len - off, "%s%s(%.2f)",
				 i ? "," : " ",
				 results[i].label, results[i].score);
		if (n < 0)
			break;
		if ((size_t)n >= buf_len - off) {
			off = buf_len - 1;
			break;
		}
		off += (size_t)n;
	}
}
