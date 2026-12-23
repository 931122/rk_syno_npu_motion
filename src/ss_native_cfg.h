#ifndef SS_NATIVE_CFG_H
#define SS_NATIVE_CFG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define SS_REGION_W 40
#define SS_REGION_H 30
#define SS_REGION_CELLS (SS_REGION_W * SS_REGION_H)

#define SS_DET_SRC_DISABLE -1
#define SS_DET_SRC_CAMERA 0
#define SS_DET_SRC_SURVEILLANCE 1

struct ss_native_cam_cfg {
	int cam_id;
	int enabled;
	char name[256];
	char recording_path[512];
	int video_type;       /* 3=H.264, 6=H.265, etc. */
	int det_src;          /* -1=disable, 0=camera, 1=Surveillance Station */
	int sensitivity;      /* 1..99 */
	int threshold;        /* 1..99 */
	int short_live_sec;
	bool has_region;
	uint8_t region[SS_REGION_CELLS]; /* 1=active, 0=masked */
};

int ss_native_load_all(const char *system_db,
		       struct ss_native_cam_cfg *out,
		       unsigned int max_cams,
		       unsigned int *nr_out);

int ss_native_load_camera(const char *system_db,
			  int cam_id,
			  struct ss_native_cam_cfg *out);

int ss_native_cam_id_from_cpid(int cpid);

bool ss_native_region_hit_xy(const struct ss_native_cam_cfg *cfg,
			     unsigned int x, unsigned int y,
			     unsigned int width, unsigned int height);

bool ss_native_region_hit_box(const struct ss_native_cam_cfg *cfg,
			      int x1, int y1, int x2, int y2,
			      unsigned int width, unsigned int height);

float ss_native_conf_from_sensitivity(int sensitivity);
unsigned int ss_native_ratio_from_threshold(int threshold);

#endif
