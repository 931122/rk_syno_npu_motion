#ifndef SS_EVENT_DB_H
#define SS_EVENT_DB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define SS_EVENT_DEFAULT_DB "/volume1/@surveillance/detection_event.db"
#define SS_THUMB_WIDTH 320
#define SS_THUMB_HEIGHT 180

struct ss_jpeg_buf {
	uint8_t *data;
	size_t len;
	size_t cap;
};

int ss_jpeg_encode_rgb(const uint8_t *rgb,
		       unsigned int width, unsigned int height,
		       int quality, struct ss_jpeg_buf *out);
int ss_jpeg_encode_nv12(const uint8_t *nv12,
			unsigned int src_w, unsigned int src_h,
			unsigned int hstride, unsigned int vstride,
			unsigned int dst_w, unsigned int dst_h,
			int quality, struct ss_jpeg_buf *out);
void ss_jpeg_free(struct ss_jpeg_buf *buf);

int ss_event_db_insert_motion(const char *detection_db,
			      const char *camera_dir,
			      int camera_id,
			      time_t start, time_t stop,
			      const char *description,
			      const struct ss_jpeg_buf *thumb,
			      bool dry_run,
			      char *thumb_token_out,
			      size_t thumb_token_len);

#endif
