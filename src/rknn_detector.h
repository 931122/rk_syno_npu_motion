#ifndef RKNN_DETECTOR_H
#define RKNN_DETECTOR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RKNN_MAX_DETECTIONS 32
#define RKNN_NUM_COCO_CLASSES 80

struct rknn_detection {
	int class_id;
	const char *label;
	float score;
	int x1;
	int y1;
	int x2;
	int y2;
};

struct rknn_detector;
struct rk_rga_ctx;

struct rknn_detect_timing {
	double pre_ms;
	double npu_ms;
	double total_ms;
	bool used_rga;
	bool zero_copy;
};

struct rknn_detector_config {
	const char *model_path;
	const char *lib_path;       /* optional explicit librknnrt.so path */
	const char *classes_spec;   /* NULL = default person/vehicle/pet, "all", or csv */
	float conf_threshold;       /* default 0.45 */
	float nms_threshold;        /* default 0.45 */
	bool disable_rga;           /* force CPU preprocessing */
	bool verbose;
};

int rknn_detector_init(struct rknn_detector **out,
		       const struct rknn_detector_config *cfg);
void rknn_detector_destroy(struct rknn_detector *det);
void rknn_detector_set_conf(struct rknn_detector *det, float conf_threshold);
struct rk_rga_ctx *rknn_detector_rga_ctx(struct rknn_detector *det);
bool rknn_detector_is_zero_copy(const struct rknn_detector *det);

int rknn_detector_detect_nv12_dmabuf(struct rknn_detector *det,
				     int src_fd,
				     const uint8_t *nv12,
				     unsigned int width, unsigned int height,
				     unsigned int hstride, unsigned int vstride,
				     struct rknn_detection *results,
				     unsigned int max_results,
				     unsigned int *nr_results,
				     struct rknn_detect_timing *timing);

int rknn_detector_detect_nv12(struct rknn_detector *det,
			      const uint8_t *nv12,
			      unsigned int width, unsigned int height,
			      unsigned int hstride, unsigned int vstride,
			      struct rknn_detection *results,
			      unsigned int max_results,
			      unsigned int *nr_results,
			      double *infer_ms);

void rknn_detector_format_summary(const struct rknn_detection *results,
				  unsigned int nr_results,
				  char *buf, size_t buf_len);

const char *rknn_coco_label(int class_id);

#endif
