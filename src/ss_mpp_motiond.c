#define _GNU_SOURCE

#include "rk_rga.h"
#include "rknn_detector.h"
#include "ss_camera.h"
#include "ss_event_db.h"
#include "ss_native_cfg.h"
#include "ss_reclog.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/resource.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <mpp_buffer.h>
#include <mpp_frame.h>
#include <mpp_packet.h>
#include <rk_mpi.h>

#define SS_MPP_MOTIOND_VERSION "1.3.4"
#define WORKER_NICE 5
#define PROC_SYSVIPC_SHM "/proc/sysvipc/shm"
#define RUNTIME_TMPFS_DIR "/run/rk-npu-motion"
#define DEFAULT_PIDFILE "/run/rk-npu-motion/ss_mpp_motiond.pid"
#define DEFAULT_LOGFILE "/var/log/surveillance/ss_mpp_motiond.log"
#define DEFAULT_CLASSES "person,bicycle,car,motorcycle,bus,truck,cat,dog"
#define LOG_ROTATE_BYTES (4U * 1024U * 1024U)
#define LOG_ROTATE_CHECK_SEC 30
#define MAX_SEGMENTS 1024
#define MAX_GROUPS 64
#define MAX_CAMERAS 64
#define MAX_RESULTS 8
#define MAX_STREAM_SLOTS 64
#define MAX_PENDING_EVENTS 64
#define MAX_PENDING_RETRIES 240
#define PENDING_STATE_VERSION "SSMPP1"
#define FRAME_PAYLOAD_OFF 36
#define MIN_FRAME_PAYLOAD 16
#define SAMPLE_STEP 32
#define RGA_DIFF_MIN_W 160U
#define RGA_DIFF_MIN_H 90U
#define RGA_DIFF_MAX_W 256U
#define RGA_DIFF_MAX_H 144U
#define DETECTOR_WARMUP_SAMPLES 5
#define EVENT_DESC_LEN 128
#define NATIVE_CFG_RELOAD_SEC 10
#define SHM_VERIFY_SEC 1
#define POLL_SLEEP_ACTIVE_US 5000
#define POLL_SLEEP_IDLE_US 10000

enum stream_codec {
	CODEC_AUTO = 0,
	CODEC_HEVC = 1,
	CODEC_H264 = 2,
};

enum detector_mode {
	DET_AUTO = 0,
	DET_DIFF = 1,
	DET_RKNN = 2,
};

enum cam_policy {
	CAM_POLICY_AUTO = 0,
	CAM_POLICY_FORCE = 1,
	CAM_POLICY_EXCLUDE = 2,
};

struct shm_seg {
	unsigned long long key;
	int shmid;
	unsigned long long size;
	int cpid;
	int nattch;
};

struct frame_hdr {
	uint32_t slot;
	uint32_t aux_len;
	uint32_t payload_len;
	uint32_t serial;
	uint32_t valid;
	uint32_t frame_type;
	uint32_t ts_lo;
	uint32_t ts_hi;
	uint32_t flags;
};

struct frame_info {
	struct shm_seg seg;
	struct frame_hdr hdr;
	size_t payload_off;
	int slot_idx;
	uint8_t nal;
	uint8_t hevc_type;
	uint8_t h264_type;
	enum stream_codec detected_codec;
	bool is_keyframe;
};

struct shm_slot_map {
	unsigned long long key;
	int shmid;
	const uint8_t *addr;
	size_t size;
};

struct shm_stream_map {
	unsigned long long first_key;
	unsigned int count;
	struct shm_slot_map slots[MAX_STREAM_SLOTS];
};

struct stream_group {
	unsigned long long ctrl_key;
	unsigned long long first_frame_key;
	unsigned int slots;
	unsigned int frames;
	uint32_t min_serial;
	uint32_t max_serial;
	int cpid;
	int cam_id;
	enum stream_codec codec;
	bool valid;
};

struct detector {
	enum detector_mode mode;
	struct rknn_detector *rknn;
	struct rk_rga_ctx *rga;
	bool rga_owned;
	bool disable_rga;
	bool rga_diff_failed_logged;
	struct rk_dmabuf diff_dmabuf;
	struct rk_dmabuf thumb_dmabuf;
	uint8_t *prev;
	uint8_t *cur;
	uint8_t *roi_mask;
	size_t prev_len;
	size_t buf_cap;
	unsigned int grid_w;
	unsigned int grid_h;
	unsigned int grid_src_w;
	unsigned int grid_src_h;
	bool grid_is_rga;
	uint32_t roi_gen;
	uint32_t grid_roi_gen;
	uint64_t frames;
	uint64_t diff_checks;
	uint64_t diff_rga_checks;
	uint64_t npu_inferences;
	uint64_t hits_count;
	uint64_t last_diff_ms;
	uint64_t last_npu_ms;
	unsigned int last_width;
	unsigned int last_height;
	double last_pre_ms;
	double last_infer_ms;
	bool last_used_rga;
	bool last_zero_copy;
	time_t last_hit_time;
	char last_hit_desc[EVENT_DESC_LEN];
	unsigned int diff_interval_ms;
	unsigned int npu_interval_ms;
	unsigned int warmup_remaining;
	unsigned int threshold;
	unsigned int ratio_permille;
	bool prefilter;
	bool capture_thumb;
	bool verbose;
	bool use_native_cfg;
	bool force_detect;
	struct ss_native_cam_cfg native_cfg;
	char last_desc[EVENT_DESC_LEN];
	struct ss_jpeg_buf last_thumb;
};

struct mpp_decoder {
	MppCtx ctx;
	MppApi *mpi;
	MppBufferGroup frame_group;
	enum stream_codec codec;
	bool submitted;
};

struct options {
	const char *config_path;
	const char *status_file;
	const char *map_path;
	const char *state_file;
	const char *camera_name;
	const char *camera_dir;
	const char *model_path;
	const char *rknn_lib;
	const char *classes_spec;
	char classes_buf[256];
	char force_cams_buf[256];
	char exclude_cams_buf[256];
	const char *detection_db;
	const char *system_db;
	const char *pidfile;
	const char *logfile;
	int camera_group;
	int camera_id;
	enum stream_codec codec;
	enum detector_mode detector_mode;
	unsigned int seconds;
	unsigned int event_seconds;
	unsigned int cooldown;
	unsigned int write_lag;
	unsigned int threshold;
	unsigned int ratio_permille;
	unsigned int diff_interval_ms;
	unsigned int npu_interval_ms;
	float conf_threshold;
	float nms_threshold;
	bool enabled;
	bool force_detect;
	bool conf_explicit;
	bool ratio_explicit;
	bool auto_mode;
	bool daemonize;
	bool use_native_cfg;
	bool no_prefilter;
	bool no_rga;
	bool reclog_only;
	bool list_groups;
	bool dry_run;
	bool verbose;
	bool bootstrap_cache;
};

struct pending_event {
	time_t start;
	time_t stop;
	time_t next_try;
	unsigned int retries;
	bool used;
	bool db_written;
	char desc[EVENT_DESC_LEN];
	struct ss_jpeg_buf thumb;
};

struct auto_worker {
	int cam_id;
	pid_t pid;
	char camera_dir[SS_CAMERA_PATH_LEN];
	char camera_name[SS_CAMERA_NAME_LEN];
};

static volatile sig_atomic_t stop_requested;
static volatile sig_atomic_t reload_requested;

static void handle_signal(int signo)
{
	(void)signo;
	stop_requested = 1;
}

static void handle_reload_signal(int signo)
{
	(void)signo;
	reload_requested = 1;
}

static uint64_t monotonic_ms_u64(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static const char *codec_name(enum stream_codec c)
{
	switch (c) {
	case CODEC_HEVC:
		return "hevc";
	case CODEC_H264:
		return "h264";
	default:
		return "auto";
	}
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"usage:\n"
		"  %s [--auto] [--daemon]                 auto-discover all cameras using native Surveillance Station settings\n"
		"  %s --list-groups                       list live SHM streams, cam_ids, and native settings\n"
		"  %s (--camera-id ID | --camera-group N | --camera-name NAME | --camera-dir DIR) [options]\n"
		"options:\n"
		"  --auto                 zero-config mode: auto-manage all cameras enabled with 'By Surveillance Station'\n"
		"  --daemon               fork to background and log to --log-file (for systemd drop-in hook)\n"
		"  --config FILE          key=value config file (auto-reloaded on mtime change or SIGHUP)\n"
		"  --status-file FILE     periodically write runtime JSON status for web UI\n"
		"  --pidfile FILE         PID file for --daemon, default %s\n"
		"  --log-file FILE        log file for --daemon, default %s\n"
		"  --system-db FILE       Surveillance Station system.db override\n"
		"  --map FILE             optional SHM group to camera name map\n"
		"  --camera-id N          Surveillance Station camera ID\n"
		"  --codec auto|hevc|h264 video codec, default auto\n"
		"  --detector auto|rknn|diff  detector backend (auto uses rknn when model is found)\n"
		"  --model FILE           RK3566/RK3568 YOLOv5 .rknn model path (auto-detected if omitted)\n"
		"  --rknn-lib FILE        explicit path to librknnrt.so\n"
		"  --classes CSV|all      target COCO classes, default person,bicycle,car,motorcycle,bus,truck,cat,dog\n"
		"  --conf FLOAT           override RKNN confidence threshold (otherwise derived from native sensitivity)\n"
		"  --nms FLOAT            RKNN NMS IoU threshold, default 0.45\n"
		"  --diff-interval-ms N   minimum ms between luma diff checks, default 200 (0 = every frame)\n"
		"  --npu-interval-ms N    minimum ms between NPU inferences, default 500\n"
		"  --no-prefilter         run NPU on schedule without luma diff prefilter\n"
		"  --no-rga               disable /dev/rga RGA2 hardware acceleration (force CPU)\n"
		"  --no-native-cfg        ignore native camdetsetting sensitivity/threshold/region\n"
		"  --force-cams CSV|all   force-manage camera IDs even when SS det_src != By SS\n"
		"  --exclude-cams CSV     exclude camera IDs from auto management\n"
		"  --force-detect         worker: ignore native det_src != By SS\n"
		"  --detection-db FILE    detection_event.db path, default %s\n"
		"  --reclog-only          only mark RecLog, skip detection_event.db & thumbnails\n"
		"  --seconds N            run time, default 0 forever\n"
		"  --event-seconds N      event length, default 10\n"
		"  --cooldown N           write cooldown, default 30\n"
		"  --write-lag N          defer RecLog write by N seconds, default 40\n"
		"  --threshold N          luma sample threshold, default 16\n"
		"  --ratio-permille N     override changed sample ratio (otherwise derived from native threshold)\n"
		"  --state-file FILE      pending-event state file\n"
		"  --dry-run              detect and report without writing RecLog or DB\n"
		"  --verbose              print detailed per-frame / NPU statistics\n"
		"  --bootstrap-cache      start from the cached keyframe (less robust)\n",
		prog, prog, prog, DEFAULT_PIDFILE, DEFAULT_LOGFILE, SS_EVENT_DEFAULT_DB);
}

static int parse_u64(const char *s, unsigned long long *val)
{
	char *end;

	errno = 0;
	*val = strtoull(s, &end, 0);
	if (errno || end == s || *end)
		return -EINVAL;
	return 0;
}

static int parse_uint(const char *s, unsigned int *val)
{
	unsigned long long parsed;
	int ret;

	ret = parse_u64(s, &parsed);
	if (ret)
		return ret;
	if (parsed > UINT_MAX)
		return -ERANGE;
	*val = (unsigned int)parsed;
	return 0;
}

static int parse_float_arg(const char *s, float *val)
{
	char *end;
	float v;

	errno = 0;
	v = strtof(s, &end);
	if (errno || end == s || *end)
		return -EINVAL;
	*val = v;
	return 0;
}

static uint32_t camera_path_hash(const char *path)
{
	uint32_t hash = 2166136261U;

	while (*path) {
		hash ^= (unsigned char)*path++;
		hash *= 16777619U;
	}
	return hash;
}

static const char *resolve_default_model(char *buf, size_t len)
{
	char exe_path[PATH_MAX];
	struct stat st;
	ssize_t n;
	const char *fallbacks[] = {
		"/var/packages/RKNPUMotion/target/models/yolov5s-640-640.rknn",
		"/usr/local/ss_mpp_motiond/models/yolov5s-640-640.rknn",
		"/usr/local/share/ss_mpp_motiond/yolov5s-640-640.rknn",
	};
	size_t i;

	n = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
	if (n > 0) {
		char *slash;

		exe_path[n] = '\0';
		slash = strrchr(exe_path, '/');
		if (slash) {
			*slash = '\0';
			if (snprintf(buf, len, "%s/../models/yolov5s-640-640.rknn",
				     exe_path) < (int)len &&
			    stat(buf, &st) == 0)
				return buf;
			if (snprintf(buf, len, "%s/models/yolov5s-640-640.rknn",
				     exe_path) < (int)len &&
			    stat(buf, &st) == 0)
				return buf;
		}
	}

	for (i = 0; i < sizeof(fallbacks) / sizeof(fallbacks[0]); i++) {
		if (stat(fallbacks[i], &st) == 0) {
			snprintf(buf, len, "%s", fallbacks[i]);
			return buf;
		}
	}
	return NULL;
}

static int read_segments(struct shm_seg *segs, int max)
{
	FILE *fp;
	char line[512];
	int n = 0;

	fp = fopen(PROC_SYSVIPC_SHM, "r");
	if (!fp)
		return -errno;

	if (!fgets(line, sizeof(line), fp)) {
		fclose(fp);
		return -EIO;
	}

	while (fgets(line, sizeof(line), fp)) {
		struct shm_seg seg;
		unsigned long long perms, cpid, lpid, uid, gid, cuid, cgid;
		unsigned long long atime, dtime, ctime, rss, swap;
		int ret;

		memset(&seg, 0, sizeof(seg));
		ret = sscanf(line,
			     "%lli %d %llo %llu %llu %llu %d %llu %llu %llu %llu %llu %llu %llu %llu %llu",
			     (long long *)&seg.key, &seg.shmid, &perms,
			     &seg.size, &cpid, &lpid, &seg.nattch, &uid, &gid,
			     &cuid, &cgid, &atime, &dtime, &ctime, &rss,
			     &swap);
		if (ret < 7)
			continue;
		if (n >= max)
			break;
		seg.cpid = (int)cpid;
		segs[n++] = seg;
	}

	fclose(fp);
	return n;
}

static uint32_t get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void read_frame_header(const uint8_t *buf, struct frame_hdr *hdr)
{
	hdr->slot = get_le32(buf + 0);
	hdr->aux_len = get_le32(buf + 4);
	hdr->payload_len = get_le32(buf + 8);
	hdr->serial = get_le32(buf + 12);
	hdr->valid = get_le32(buf + 16);
	hdr->frame_type = get_le32(buf + 20);
	hdr->ts_lo = get_le32(buf + 24);
	hdr->ts_hi = get_le32(buf + 28);
	hdr->flags = get_le32(buf + 32);
}

static uint32_t frame_actual_len(const struct frame_hdr *hdr)
{
	/*
	 * Surveillance Station SysV SHM header layout:
	 *   +0x04 (aux_len)     = actual encoded frame byte length
	 *   +0x08 (payload_len) = slot buffer capacity (e.g. 131072..439117)
	 * Still-scene HEVC P-frames can be as small as ~50-120 bytes; never
	 * fall back to payload_len when aux_len is non-zero, or trailing
	 * garbage bytes past aux_len will cause RK MPP rkvdec2 CABAC parser
	 * timeouts and hardware resets.
	 */
	if (hdr->aux_len > 0) {
		if (hdr->aux_len >= MIN_FRAME_PAYLOAD &&
		    (hdr->payload_len == 0 || hdr->aux_len <= hdr->payload_len))
			return hdr->aux_len;
		return 0;
	}
	return hdr->payload_len;
}

static bool same_frame(const struct frame_hdr *a, const struct frame_hdr *b)
{
	return a->serial == b->serial &&
	       a->aux_len == b->aux_len &&
	       a->payload_len == b->payload_len &&
	       a->valid == 1 && b->valid == 1;
}

static uint64_t frame_timestamp(const struct frame_info *frame)
{
	return ((uint64_t)frame->hdr.ts_hi << 32) | frame->hdr.ts_lo;
}

static int attach_seg(int shmid, const void **addr, unsigned long long *size)
{
	struct shmid_ds ds;
	void *ptr;

	if (shmctl(shmid, IPC_STAT, &ds) < 0)
		return -errno;

	ptr = shmat(shmid, NULL, SHM_RDONLY);
	if (ptr == (void *)-1)
		return -errno;

	*addr = ptr;
	*size = ds.shm_segsz;
	return 0;
}

static int find_payload(const uint8_t *buf, size_t len, size_t *off)
{
	size_t i;

	for (i = FRAME_PAYLOAD_OFF; i + 5 < len && i < 128; i++) {
		if (!buf[i] && !buf[i + 1] && !buf[i + 2] &&
		    buf[i + 3] == 1) {
			*off = i;
			return 0;
		}
	}

	return -ENOENT;
}

static void probe_nal_stream(const uint8_t *payload, size_t len,
			     enum stream_codec *codec_out,
			     bool *is_keyframe_out)
{
	size_t limit = len < 2048 ? len : 2048;
	size_t i = 0;
	bool saw_hevc_vps = false, saw_hevc_sps = false, saw_hevc_idr = false;
	bool saw_h264_sps = false, saw_h264_pps = false, saw_h264_idr = false;

	*codec_out = CODEC_AUTO;
	*is_keyframe_out = false;

	while (i + 5 < limit) {
		size_t sc_len = 0;

		if (payload[i] == 0 && payload[i + 1] == 0) {
			if (payload[i + 2] == 1)
				sc_len = 3;
			else if (payload[i + 2] == 0 && payload[i + 3] == 1)
				sc_len = 4;
		}
		if (!sc_len) {
			i++;
			continue;
		}

		uint8_t b0 = payload[i + sc_len];
		uint8_t b1 = payload[i + sc_len + 1];
		uint8_t hevc_t = (b0 >> 1) & 0x3f;
		uint8_t h264_t = b0 & 0x1f;
		bool hevc_hdr_ok = ((b0 & 0x80) == 0) && ((b1 & 0x07) != 0);

		if (hevc_hdr_ok) {
			if (hevc_t == 32)
				saw_hevc_vps = true;
			else if (hevc_t == 33)
				saw_hevc_sps = true;
			else if (hevc_t == 19 || hevc_t == 20 || hevc_t == 21)
				saw_hevc_idr = true;
		}

		if ((b0 & 0x80) == 0) {
			if (h264_t == 7 && !saw_hevc_vps)
				saw_h264_sps = true;
			else if (h264_t == 8 && !saw_hevc_vps)
				saw_h264_pps = true;
			else if (h264_t == 5 && !saw_hevc_vps)
				saw_h264_idr = true;
		}

		i += sc_len + 1;
	}

	if (saw_hevc_vps || (saw_hevc_sps && !saw_h264_sps) || saw_hevc_idr) {
		*codec_out = CODEC_HEVC;
		*is_keyframe_out = saw_hevc_vps || saw_hevc_sps || saw_hevc_idr;
	} else if (saw_h264_sps || (saw_h264_pps && saw_h264_idr) || saw_h264_idr) {
		*codec_out = CODEC_H264;
		*is_keyframe_out = saw_h264_sps || saw_h264_idr;
	}
}

static int parse_frame_segment(const struct shm_seg *seg, struct frame_info *fi)
{
	const uint8_t *buf;
	const void *addr;
	unsigned long long size;
	size_t off;
	int ret;

	if (seg->size < 64 || seg->size > 4 * 1024 * 1024)
		return -EINVAL;

	ret = attach_seg(seg->shmid, &addr, &size);
	if (ret)
		return ret;

	buf = addr;
	memset(fi, 0, sizeof(*fi));

	read_frame_header(buf, &fi->hdr);

	ret = find_payload(buf, (size_t)size, &off);
	if (ret)
		goto out;

	uint32_t flen = frame_actual_len(&fi->hdr);

	if (fi->hdr.valid != 1 || flen < MIN_FRAME_PAYLOAD ||
	    flen + off > size) {
		ret = -EINVAL;
		goto out;
	}

	fi->seg = *seg;
	fi->payload_off = off;
	fi->nal = buf[off + 4];
	fi->hevc_type = (fi->nal >> 1) & 0x3f;
	fi->h264_type = fi->nal & 0x1f;
	probe_nal_stream(buf + off, flen,
			 &fi->detected_codec, &fi->is_keyframe);
	if (fi->hdr.frame_type == 2)
		fi->is_keyframe = true;

out:
	shmdt(addr);
	return ret;
}

static int cmp_seg_key(const void *a, const void *b)
{
	const struct shm_seg *sa = a;
	const struct shm_seg *sb = b;

	if (sa->key < sb->key)
		return -1;
	if (sa->key > sb->key)
		return 1;
	return 0;
}

static int cmp_frame_time(const void *a, const void *b)
{
	const struct frame_info *fa = a;
	const struct frame_info *fb = b;
	uint64_t ta = frame_timestamp(fa);
	uint64_t tb = frame_timestamp(fb);

	if (ta < tb)
		return -1;
	if (ta > tb)
		return 1;
	return 0;
}

static const struct shm_seg *find_seg_by_key(const struct shm_seg *segs, int n,
					     unsigned long long key)
{
	int i;

	for (i = 0; i < n; i++) {
		if (segs[i].key == key)
			return &segs[i];
	}

	return NULL;
}

static unsigned long long ctrl_first_frame_key(const struct shm_seg *seg)
{
	const uint8_t *buf;
	const void *addr;
	unsigned long long size;
	unsigned long long key = 0;

	if (seg->size < 64 || seg->size > 65536)
		return 0;
	if (attach_seg(seg->shmid, &addr, &size))
		return 0;

	buf = addr;
	key = get_le32(buf + 0x34);
	shmdt(addr);
	return key;
}

static int group_frame_count(const struct shm_seg *segs, int n,
			     unsigned long long first_key,
			     struct stream_group *grp, bool quick)
{
	unsigned int i;

	memset(grp, 0, sizeof(*grp));
	grp->first_frame_key = first_key;
	grp->cam_id = -1;

	for (i = 0; i < MAX_STREAM_SLOTS; i++) {
		const struct shm_seg *seg;
		struct frame_info fi;

		seg = find_seg_by_key(segs, n, first_key + i);
		if (!seg)
			break;
		grp->slots = i + 1;
		if (quick && grp->frames >= 2)
			continue;
		if (parse_frame_segment(seg, &fi))
			continue;

		if (grp->codec == CODEC_AUTO && fi.detected_codec != CODEC_AUTO)
			grp->codec = fi.detected_codec;
		if (!grp->frames || fi.hdr.serial < grp->min_serial)
			grp->min_serial = fi.hdr.serial;
		if (!grp->frames || fi.hdr.serial > grp->max_serial)
			grp->max_serial = fi.hdr.serial;
		grp->frames++;
	}

	grp->valid = grp->frames >= 2;
	return (int)grp->frames;
}

static int find_groups_ex(const struct shm_seg *segs, int n,
			  struct stream_group *groups, int max_groups,
			  bool quick)
{
	struct shm_seg sorted[MAX_SEGMENTS];
	int i, nr = 0;

	memcpy(sorted, segs, sizeof(*segs) * (size_t)n);
	qsort(sorted, (size_t)n, sizeof(sorted[0]), cmp_seg_key);

	for (i = 0; i < n && nr < max_groups; i++) {
		struct stream_group grp;
		unsigned long long first_key;

		first_key = ctrl_first_frame_key(&sorted[i]);
		if (!first_key)
			continue;
		if (!group_frame_count(sorted, n, first_key, &grp, quick))
			continue;
		if (!grp.valid)
			continue;

		grp.ctrl_key = sorted[i].key;
		grp.cpid = sorted[i].cpid;
		grp.cam_id = ss_native_cam_id_from_cpid(sorted[i].cpid);
		groups[nr++] = grp;
	}

	return nr;
}

static int find_groups(const struct shm_seg *segs, int n,
		       struct stream_group *groups, int max_groups)
{
	return find_groups_ex(segs, n, groups, max_groups, false);
}

static int cmd_list_groups(const char *system_db)
{
	struct shm_seg segs[MAX_SEGMENTS];
	struct stream_group groups[MAX_GROUPS];
	struct ss_camera cams[MAX_CAMERAS];
	struct ss_native_cam_cfg ncfgs[MAX_CAMERAS];
	unsigned int nr_cams = 0, nr_ncfgs = 0;
	int n, nr, i;

	n = read_segments(segs, MAX_SEGMENTS);
	if (n < 0) {
		fprintf(stderr, "failed to read shm segments: %d\n", n);
		return 1;
	}
	nr = find_groups(segs, n, groups, MAX_GROUPS);
	printf("SHM groups found: %d\n", nr);
	for (i = 0; i < nr; i++) {
		printf("  group=%d cam_id=%d cpid=%d ctrl=0x%08llx first_frame=0x%08llx slots=%u frames=%u codec=%s serial=%u..%u\n",
		       i, groups[i].cam_id, groups[i].cpid,
		       groups[i].ctrl_key, groups[i].first_frame_key,
		       groups[i].slots, groups[i].frames,
		       codec_name(groups[i].codec),
		       groups[i].min_serial, groups[i].max_serial);
	}

	if (!ss_camera_discover(cams, MAX_CAMERAS, &nr_cams)) {
		printf("Discovered camera dirs: %u\n", nr_cams);
		for (i = 0; i < (int)nr_cams; i++) {
			printf("  id=%d name=%s dir=%s\n",
			       cams[i].id, cams[i].name, cams[i].camera_dir);
		}
	}

	if (!ss_native_load_all(system_db, ncfgs, MAX_CAMERAS, &nr_ncfgs)) {
		printf("Native Surveillance Station motion settings: %u\n", nr_ncfgs);
		for (i = 0; i < (int)nr_ncfgs; i++) {
			printf("  cam_id=%d enabled=%d name=%s det_src=%d sensitivity=%d(conf=%.2f) threshold=%d(ratio=%u) region=%s\n",
			       ncfgs[i].cam_id, ncfgs[i].enabled, ncfgs[i].name,
			       ncfgs[i].det_src,
			       ncfgs[i].sensitivity,
			       ss_native_conf_from_sensitivity(ncfgs[i].sensitivity),
			       ncfgs[i].threshold,
			       ss_native_ratio_from_threshold(ncfgs[i].threshold),
			       ncfgs[i].has_region ? "custom-40x30" : "full");
		}
	}
	return 0;
}

static int select_group(const struct shm_seg *segs, int n, int group_index,
			int camera_id, unsigned long long *first_key,
			unsigned int *slots, enum stream_codec *detected_codec)
{
	struct stream_group groups[MAX_GROUPS];
	int nr, i, picked = -1;

	nr = find_groups(segs, n, groups, MAX_GROUPS);
	if (group_index >= 0 && group_index < nr) {
		picked = group_index;
	} else if (camera_id >= 0) {
		for (i = 0; i < nr; i++) {
			if (groups[i].cam_id == camera_id) {
				picked = i;
				break;
			}
		}
	}
	if (picked < 0)
		return -ENOENT;

	*first_key = groups[picked].first_frame_key;
	*slots = groups[picked].slots;
	if (detected_codec)
		*detected_codec = groups[picked].codec;
	printf("[cam %d] selected group=%d cpid=%d ctrl=0x%08llx first_frame=0x%08llx slots=%u codec=%s\n",
	       camera_id, picked, groups[picked].cpid, groups[picked].ctrl_key,
	       *first_key, *slots, codec_name(groups[picked].codec));
	return 0;
}

static void shm_stream_detach(struct shm_stream_map *map)
{
	unsigned int i;

	if (!map)
		return;
	for (i = 0; i < map->count; i++) {
		if (map->slots[i].addr)
			shmdt(map->slots[i].addr);
	}
	memset(map, 0, sizeof(*map));
}

static int shm_stream_attach(const struct shm_seg *segs, int n,
			     unsigned long long first_key, unsigned int slots,
			     struct shm_stream_map *map)
{
	unsigned int i, attached = 0;

	shm_stream_detach(map);
	if (!first_key || !slots)
		return -EINVAL;
	if (slots > MAX_STREAM_SLOTS)
		slots = MAX_STREAM_SLOTS;

	map->first_key = first_key;
	for (i = 0; i < slots; i++) {
		unsigned long long key = first_key + i;
		const struct shm_seg *seg = find_seg_by_key(segs, n, key);
		const void *addr = NULL;
		unsigned long long size = 0;
		struct shm_slot_map *slot = &map->slots[map->count];

		slot->key = key;
		slot->shmid = -1;
		slot->addr = NULL;
		slot->size = 0;
		map->count++;

		if (!seg || seg->size < 64 || seg->size > 8 * 1024 * 1024)
			continue;
		if (attach_seg(seg->shmid, &addr, &size))
			continue;

		slot->shmid = seg->shmid;
		slot->addr = (const uint8_t *)addr;
		slot->size = (size_t)size;
		attached++;
	}

	if (attached < 2) {
		shm_stream_detach(map);
		return -ENOENT;
	}
	return 0;
}

/*
 * sscamerad dynamically resizes individual SHM slots when a keyframe exceeds
 * the current slot capacity by calling IPC_RMID on the old shmid and creating
 * a larger segment under the same SysV key. Re-attaching changed slots in place
 * prevents missed frames, decoder resets, and zombie SHM retention.
 */
static int shm_stream_refresh_slots(struct shm_stream_map *map,
				    int camera_id, bool log_reattach)
{
	unsigned int i;
	int reattached = 0;

	if (!map || !map->count)
		return 0;

	for (i = 0; i < map->count; i++) {
		struct shm_slot_map *slot = &map->slots[i];
		int cur_id = shmget((key_t)slot->key, 0, 0);

		if (cur_id < 0) {
			if (slot->addr) {
				struct shmid_ds ds;

				if (shmctl(slot->shmid, IPC_STAT, &ds) < 0 ||
				    (ds.shm_perm.mode & SHM_DEST)) {
					shmdt(slot->addr);
					slot->addr = NULL;
					slot->shmid = -1;
					slot->size = 0;
				}
			}
			continue;
		}

		if (cur_id == slot->shmid && slot->addr)
			continue;

		if (slot->addr) {
			shmdt(slot->addr);
			slot->addr = NULL;
			slot->shmid = -1;
			slot->size = 0;
		}

		{
			const void *addr = NULL;
			unsigned long long size = 0;

			if (attach_seg(cur_id, &addr, &size) == 0) {
				if (size >= 64 && size <= 8 * 1024 * 1024) {
					slot->shmid = cur_id;
					slot->addr = (const uint8_t *)addr;
					slot->size = (size_t)size;
					reattached++;
				} else {
					shmdt(addr);
				}
			}
		}
	}

	if (reattached > 0 && log_reattach) {
		printf("[cam %d] reattached %d resized SHM slot(s)\n",
		       camera_id, reattached);
	}
	return reattached;
}

static bool shm_stream_alive(const struct shm_stream_map *map)
{
	unsigned int i, alive = 0;

	if (!map || map->count < 2)
		return false;
	for (i = 0; i < map->count; i++) {
		struct shmid_ds ds;

		if (!map->slots[i].addr || map->slots[i].shmid < 0)
			continue;
		if (shmctl(map->slots[i].shmid, IPC_STAT, &ds) < 0)
			continue;
		if (ds.shm_perm.mode & SHM_DEST)
			continue;
		alive++;
	}
	return alive >= 2;
}

static int shm_stream_collect(const struct shm_stream_map *map,
			      uint64_t last_timestamp, bool filter_old,
			      struct frame_info *frames, int max)
{
	unsigned int i;
	int nr = 0;

	for (i = 0; i < map->count && nr < max; i++) {
		const struct shm_slot_map *slot = &map->slots[i];
		const uint8_t *buf = slot->addr;
		struct frame_info fi;
		uint32_t flen;
		size_t off;
		uint64_t ts;

		if (!buf || slot->size < 64)
			continue;

		memset(&fi, 0, sizeof(fi));
		read_frame_header(buf, &fi.hdr);
		if (fi.hdr.valid != 1)
			continue;

		ts = frame_timestamp(&fi);
		if (filter_old && ts <= last_timestamp)
			continue;

		flen = frame_actual_len(&fi.hdr);
		if (flen < MIN_FRAME_PAYLOAD)
			continue;
		if (find_payload(buf, slot->size, &off) ||
		    flen + off > slot->size)
			continue;

		fi.seg.key = slot->key;
		fi.seg.shmid = slot->shmid;
		fi.seg.size = slot->size;
		fi.payload_off = off;
		fi.slot_idx = (int)i;
		fi.nal = buf[off + 4];
		fi.hevc_type = (fi.nal >> 1) & 0x3f;
		fi.h264_type = fi.nal & 0x1f;
		probe_nal_stream(buf + off, flen,
				 &fi.detected_codec, &fi.is_keyframe);
		if (fi.hdr.frame_type == 2)
			fi.is_keyframe = true;

		frames[nr++] = fi;
	}

	if (nr > 1)
		qsort(frames, (size_t)nr, sizeof(frames[0]), cmp_frame_time);
	return nr;
}

static int copy_frame_payload_mapped(const struct shm_stream_map *map,
				     const struct frame_info *fi,
				     uint8_t **buf_inout, size_t *cap_inout,
				     size_t *out_len)
{
	const struct shm_slot_map *slot;
	const uint8_t *buf;
	struct frame_hdr before, after;
	size_t payload_off;
	uint32_t flen;

	if (!map || !fi || fi->slot_idx < 0 ||
	    (unsigned int)fi->slot_idx >= map->count)
		return -EINVAL;

	slot = &map->slots[fi->slot_idx];
	buf = slot->addr;
	read_frame_header(buf, &before);
	flen = frame_actual_len(&before);
	if (!same_frame(&fi->hdr, &before) ||
	    flen < MIN_FRAME_PAYLOAD ||
	    find_payload(buf, slot->size, &payload_off) ||
	    payload_off + flen > slot->size)
		return -EINVAL;

	if (flen > *cap_inout) {
		size_t ncap = flen < 262144 ? 262144 : ((size_t)flen + 65535) & ~(size_t)65535;
		uint8_t *nbuf = realloc(*buf_inout, ncap);

		if (!nbuf)
			return -ENOMEM;
		*buf_inout = nbuf;
		*cap_inout = ncap;
	}

	memcpy(*buf_inout, buf + payload_off, flen);
	__sync_synchronize();
	read_frame_header(buf, &after);
	if (!same_frame(&before, &after))
		return -EAGAIN;

	*out_len = flen;
	return 0;
}

static void lower_worker_threads_nice(int target_nice)
{
	DIR *dir;
	struct dirent *de;

	/*
	 * Rockchip rknpu driver elevates the calling thread to nice -19 during
	 * rknn_init(), which is then inherited by MPP worker threads and can
	 * preempt DSM's nginx/synoscgi (-10). Demoting nice to +5 requires no
	 * elevated privileges and keeps web UI responsiveness smooth.
	 */
	errno = 0;
	if (getpriority(PRIO_PROCESS, 0) < target_nice && errno == 0)
		setpriority(PRIO_PROCESS, 0, target_nice);

	dir = opendir("/proc/self/task");
	if (!dir)
		return;
	while ((de = readdir(dir))) {
		char *end = NULL;
		long tid;

		if (!isdigit((unsigned char)de->d_name[0]))
			continue;
		tid = strtol(de->d_name, &end, 10);
		if (end == de->d_name || *end || tid <= 0)
			continue;
		errno = 0;
		if (getpriority(PRIO_PROCESS, (id_t)tid) < target_nice && errno == 0)
			setpriority(PRIO_PROCESS, (id_t)tid, target_nice);
	}
	closedir(dir);
}

static int decoder_init(struct mpp_decoder *dec, enum stream_codec codec,
			bool error_concealment)
{
	RK_U32 enable = 1;
	MppCodingType coding;
	MPP_RET ret;

	memset(dec, 0, sizeof(*dec));
	dec->codec = codec == CODEC_H264 ? CODEC_H264 : CODEC_HEVC;
	coding = dec->codec == CODEC_H264 ?
		 MPP_VIDEO_CodingAVC : MPP_VIDEO_CodingHEVC;

	ret = mpp_create(&dec->ctx, &dec->mpi);
	if (ret)
		return -EIO;

	ret = mpp_init(dec->ctx, MPP_CTX_DEC, coding);
	if (ret) {
		mpp_destroy(dec->ctx);
		dec->ctx = NULL;
		return -EIO;
	}
	if (error_concealment) {
		dec->mpi->control(dec->ctx, MPP_DEC_SET_DISABLE_ERROR, &enable);
		dec->mpi->control(dec->ctx, MPP_DEC_SET_DISABLE_DPB_CHECK, &enable);
	}

	lower_worker_threads_nice(WORKER_NICE);
	printf("mpp: initialized %s hardware decoder\n", codec_name(dec->codec));
	return 0;
}

static long read_meminfo_kb(const char *key)
{
	char line[256];
	FILE *fp;
	long value = -1;
	size_t key_len = strlen(key);

	fp = fopen("/proc/meminfo", "r");
	if (!fp)
		return -1;

	while (fgets(line, sizeof(line), fp)) {
		if (strncmp(line, key, key_len) || line[key_len] != ':')
			continue;
		value = strtol(line + key_len + 1, NULL, 10);
		break;
	}

	fclose(fp);
	return value;
}

static void print_decoder_init_hint(void)
{
	long cma_total = read_meminfo_kb("CmaTotal");
	long cma_free = read_meminfo_kb("CmaFree");

	if (cma_total >= 0 || cma_free >= 0) {
		fprintf(stderr, "mpp init failed; CmaTotal=%ld kB CmaFree=%ld kB\n",
			cma_total, cma_free);
		if (cma_free >= 0 && cma_free < 1024)
			fprintf(stderr,
				"mpp init hint: video HAL needs DMA buffers; "
				"CMA is nearly exhausted.\n");
	}
}

static int decoder_info_change(struct mpp_decoder *dec, MppFrame frame);

static void decoder_deinit(struct mpp_decoder *dec)
{
	MppPacket packet = NULL;
	RK_S32 timeout = 100;
	int i;

	if (!dec->ctx)
		return;

	if (dec->submitted && !mpp_packet_init(&packet, NULL, 0)) {
		mpp_packet_set_eos(packet);
		for (i = 0; i < 100; i++) {
			if (dec->mpi->decode_put_packet(dec->ctx, packet) == MPP_OK)
				break;
			usleep(1000);
		}
		mpp_packet_deinit(&packet);

		for (i = 0; i < 100; i++) {
			MppFrame frame = NULL;

			dec->mpi->control(dec->ctx, MPP_SET_OUTPUT_TIMEOUT, &timeout);
			if (dec->mpi->decode_get_frame(dec->ctx, &frame) || !frame)
				continue;
			if (mpp_frame_get_info_change(frame))
				decoder_info_change(dec, frame);
			if (mpp_frame_get_eos(frame)) {
				mpp_frame_deinit(&frame);
				break;
			}
			mpp_frame_deinit(&frame);
		}
	}

	dec->mpi->reset(dec->ctx);
	mpp_destroy(dec->ctx);
	dec->ctx = NULL;
	if (dec->frame_group) {
		mpp_buffer_group_put(dec->frame_group);
		dec->frame_group = NULL;
	}
}

static int decoder_info_change(struct mpp_decoder *dec, MppFrame frame)
{
	size_t frame_size = mpp_frame_get_buf_size(frame);
	RK_U32 size;
	MPP_RET ret;

	if (frame_size > UINT_MAX)
		return -EOVERFLOW;
	size = (RK_U32)frame_size;

	if (!dec->frame_group) {
		static const struct {
			MppBufferType type;
			const char *name;
		} modes[] = {
			{ MPP_BUFFER_TYPE_DMA_HEAP | MPP_BUFFER_FLAGS_DMA32, "dma_heap+dma32" },
			{ MPP_BUFFER_TYPE_DRM | MPP_BUFFER_FLAGS_DMA32, "drm+dma32" },
			{ MPP_BUFFER_TYPE_DRM, "drm" },
		};
		size_t i;

		ret = MPP_NOK;
		for (i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
			ret = mpp_buffer_group_get_internal(&dec->frame_group,
							    modes[i].type);
			if (ret == MPP_OK) {
				printf("mpp: frame buffer group=%s frame_size=%u limit=20\n",
				       modes[i].name, (unsigned int)size);
				break;
			}
		}
		if (ret != MPP_OK)
			return -EIO;
	}

	ret = mpp_buffer_group_limit_config(dec->frame_group, size, 20);
	if (ret)
		return -EIO;
	ret = dec->mpi->control(dec->ctx, MPP_DEC_SET_EXT_BUF_GROUP,
				dec->frame_group);
	if (ret)
		return -EIO;
	ret = dec->mpi->control(dec->ctx, MPP_DEC_SET_INFO_CHANGE_READY, NULL);
	return ret ? -EIO : 0;
}

static void apply_native_cfg_to_detector(struct detector *det,
					 const struct options *opt,
					 const struct ss_native_cam_cfg *ncfg,
					 bool log_change)
{
	bool roi_changed = !det->use_native_cfg ||
			   det->native_cfg.has_region != ncfg->has_region ||
			   memcmp(det->native_cfg.region, ncfg->region,
				  sizeof(ncfg->region)) != 0;
	bool changed = roi_changed ||
		       det->native_cfg.det_src != ncfg->det_src ||
		       det->native_cfg.sensitivity != ncfg->sensitivity ||
		       det->native_cfg.threshold != ncfg->threshold;

	det->native_cfg = *ncfg;
	det->use_native_cfg = true;
	if (roi_changed)
		det->roi_gen++;

	if (!opt->ratio_explicit)
		det->ratio_permille = ss_native_ratio_from_threshold(ncfg->threshold);
	if (!opt->conf_explicit && det->rknn)
		rknn_detector_set_conf(det->rknn,
				       ss_native_conf_from_sensitivity(ncfg->sensitivity));

	if (log_change && changed) {
		printf("[cam %d] native cfg applied: det_src=%d%s sensitivity=%d(conf=%.2f) threshold=%d(ratio=%u) region=%s\n",
		       ncfg->cam_id, ncfg->det_src,
		       det->force_detect ? "(forced)" : "",
		       ncfg->sensitivity,
		       opt->conf_explicit ? opt->conf_threshold :
		       ss_native_conf_from_sensitivity(ncfg->sensitivity),
		       ncfg->threshold, det->ratio_permille,
		       ncfg->has_region ? "custom-40x30" : "full");
	}
}

static void detector_init_rga(struct detector *det)
{
	det->diff_dmabuf.fd = -1;
	det->thumb_dmabuf.fd = -1;

	if (det->disable_rga)
		return;

	if (det->rknn)
		det->rga = rknn_detector_rga_ctx(det->rknn);

	if (!det->rga) {
		if (rk_rga_open(&det->rga) == 0)
			det->rga_owned = true;
	}

	if (det->rga) {
		size_t diff_bytes = (size_t)RGA_DIFF_MAX_W * RGA_DIFF_MAX_H * 3 / 2;

		if (rk_dmabuf_alloc(&det->diff_dmabuf, diff_bytes, true) != 0) {
			det->diff_dmabuf.fd = -1;
		} else {
			printf("rga2: luma diff accelerator ready (%s, heap=%s)\n",
			       det->rga->version, det->diff_dmabuf.heap_name);
		}
	}
}

static void detector_reset_diff(struct detector *det)
{
	det->prev_len = 0;
	det->last_diff_ms = 0;
	det->warmup_remaining = DETECTOR_WARMUP_SAMPLES;
}

static void detector_cleanup(struct detector *det)
{
	ss_jpeg_free(&det->last_thumb);
	free(det->prev);
	free(det->cur);
	free(det->roi_mask);
	rk_dmabuf_free(&det->diff_dmabuf);
	rk_dmabuf_free(&det->thumb_dmabuf);
	if (det->rga_owned)
		rk_rga_close(det->rga);
	rknn_detector_destroy(det->rknn);
	det->prev = NULL;
	det->cur = NULL;
	det->roi_mask = NULL;
	det->rga = NULL;
	det->rknn = NULL;
}

static int detector_prepare_grid(struct detector *det,
				 unsigned int src_w, unsigned int src_h,
				 unsigned int gw, unsigned int gh,
				 bool is_rga)
{
	size_t need = (size_t)gw * gh;
	bool geom_changed = det->grid_w != gw || det->grid_h != gh ||
			    det->grid_src_w != src_w || det->grid_src_h != src_h ||
			    det->grid_is_rga != is_rga;
	bool mask_stale = geom_changed || det->grid_roi_gen != det->roi_gen;

	if (need > det->buf_cap) {
		uint8_t *p = malloc(need);
		uint8_t *c = malloc(need);
		uint8_t *m = malloc(need);

		if (!p || !c || !m) {
			free(p);
			free(c);
			free(m);
			return -ENOMEM;
		}
		free(det->prev);
		free(det->cur);
		free(det->roi_mask);
		det->prev = p;
		det->cur = c;
		det->roi_mask = m;
		det->buf_cap = need;
		det->prev_len = 0;
		mask_stale = true;
	} else if (geom_changed) {
		det->prev_len = 0;
	}

	if (mask_stale) {
		unsigned int gx, gy;
		size_t pos = 0;
		bool use_roi = det->use_native_cfg && det->native_cfg.has_region;

		if (!use_roi) {
			memset(det->roi_mask, 1, need);
		} else {
			for (gy = 0; gy < gh; gy++) {
				unsigned int sy = is_rga ?
					(unsigned int)(((uint64_t)gy * src_h + src_h / 2) / gh) :
					gy * SAMPLE_STEP;
				if (sy >= src_h)
					sy = src_h - 1;
				for (gx = 0; gx < gw; gx++) {
					unsigned int sx = is_rga ?
						(unsigned int)(((uint64_t)gx * src_w + src_w / 2) / gw) :
						gx * SAMPLE_STEP;
					if (sx >= src_w)
						sx = src_w - 1;
					det->roi_mask[pos++] =
						ss_native_region_hit_xy(&det->native_cfg,
									sx, sy,
									src_w, src_h) ? 1 : 0;
				}
			}
		}

		det->grid_w = gw;
		det->grid_h = gh;
		det->grid_src_w = src_w;
		det->grid_src_h = src_h;
		det->grid_is_rga = is_rga;
		det->grid_roi_gen = det->roi_gen;
	}

	return 0;
}

static void detector_capture_thumb(struct detector *det, int src_fd,
				   const uint8_t *nv12,
				   unsigned int width, unsigned int height,
				   unsigned int hstride, unsigned int vstride)
{
	ss_jpeg_free(&det->last_thumb);

	if (det->rga && src_fd >= 0) {
		size_t thumb_bytes = (size_t)SS_THUMB_WIDTH * SS_THUMB_HEIGHT * 3;

		if (det->thumb_dmabuf.fd < 0)
			rk_dmabuf_alloc(&det->thumb_dmabuf, thumb_bytes, true);

		if (det->thumb_dmabuf.fd >= 0 &&
		    rk_rga_nv12_to_rgb_scale(det->rga, src_fd,
					     width, height, hstride, vstride,
					     &det->thumb_dmabuf,
					     SS_THUMB_WIDTH, SS_THUMB_HEIGHT) == 0) {
			int jret;

			rk_dmabuf_sync(&det->thumb_dmabuf, true, true, false);
			jret = ss_jpeg_encode_rgb((const uint8_t *)det->thumb_dmabuf.virt,
						  SS_THUMB_WIDTH, SS_THUMB_HEIGHT,
						  75, &det->last_thumb);
			rk_dmabuf_sync(&det->thumb_dmabuf, false, true, false);
			if (jret == 0)
				return;
		}
	}

	if (nv12) {
		ss_jpeg_encode_nv12(nv12, width, height, hstride, vstride,
				    SS_THUMB_WIDTH, SS_THUMB_HEIGHT,
				    75, &det->last_thumb);
	}
}

static unsigned int compute_luma_diff(const uint8_t *cur, uint8_t *prev,
				      const uint8_t *roi_mask, size_t len,
				      bool has_prev, bool use_roi,
				      unsigned int threshold,
				      unsigned int *out_samples,
				      unsigned int *out_changed)
{
	size_t i;
	unsigned int samples = 0, changed = 0;
	int thr = (int)threshold;

	if (has_prev) {
		if (!use_roi) {
			samples = (unsigned int)len;
			for (i = 0; i < len; i++) {
				int d = (int)cur[i] - (int)prev[i];

				if (d < 0)
					d = -d;
				if (d >= thr)
					changed++;
			}
		} else {
			for (i = 0; i < len; i++) {
				if (!roi_mask[i])
					continue;
				int d = (int)cur[i] - (int)prev[i];

				if (d < 0)
					d = -d;
				if (d >= thr)
					changed++;
				samples++;
			}
		}
	}

	memcpy(prev, cur, len);
	*out_samples = samples;
	*out_changed = changed;
	return samples ? (changed * 1000U / samples) : 0;
}

static int detector_frame(struct detector *det, MppFrame frame,
			  time_t now_sec, time_t next_write, bool *motion)
{
	MppBuffer buf;
	const uint8_t *ptr = NULL;
	int src_fd;
	unsigned int width, height, hstride, vstride;
	unsigned int samples = 0, changed = 0, ratio = 0;
	uint64_t now_ms;
	bool diff_hit = false;
	bool used_rga_diff = false;
	bool use_roi;
	bool in_cooldown;

	*motion = false;

	if (mpp_frame_get_info_change(frame))
		return 0;
	if (mpp_frame_get_errinfo(frame) || mpp_frame_get_discard(frame))
		return 0;

	buf = mpp_frame_get_buffer(frame);
	if (!buf)
		return -EINVAL;

	width = mpp_frame_get_width(frame);
	height = mpp_frame_get_height(frame);
	hstride = mpp_frame_get_hor_stride(frame);
	vstride = mpp_frame_get_ver_stride(frame);
	if (!width || !height || hstride < width || vstride < height)
		return -EINVAL;

	det->frames++;
	det->last_width = width;
	det->last_height = height;

	/* If native cfg is loaded and user disabled By Surveillance Station (unless force-managed), idle quietly */
	if (det->use_native_cfg && !det->force_detect &&
	    det->native_cfg.det_src != SS_DET_SRC_SURVEILLANCE)
		return 0;

	now_ms = monotonic_ms_u64();
	if (det->diff_interval_ms > 0 && det->last_diff_ms != 0 &&
	    now_ms - det->last_diff_ms < det->diff_interval_ms)
		return 0;
	det->last_diff_ms = now_ms;

	src_fd = mpp_buffer_get_fd(buf);
	use_roi = det->use_native_cfg && det->native_cfg.has_region;

	if (det->rga && det->diff_dmabuf.fd >= 0 && src_fd >= 0) {
		unsigned int gw = (width + 14U) / 15U;
		unsigned int gh = (height + 14U) / 15U;

		if (gw < RGA_DIFF_MIN_W)
			gw = RGA_DIFF_MIN_W;
		if (gh < RGA_DIFF_MIN_H)
			gh = RGA_DIFF_MIN_H;
		gw = (gw + 3U) & ~3U;
		gh = (gh + 1U) & ~1U;
		if (gw > RGA_DIFF_MAX_W)
			gw = RGA_DIFF_MAX_W;
		if (gh > RGA_DIFF_MAX_H)
			gh = RGA_DIFF_MAX_H;

		if (width <= gw * 16U && height <= gh * 16U &&
		    detector_prepare_grid(det, width, height, gw, gh, true) == 0) {
			int rret = rk_rga_nv12_to_luma(det->rga, src_fd,
						       width, height,
						       hstride, vstride,
						       &det->diff_dmabuf,
						       gw, gh);
			if (rret == 0) {
				size_t need = (size_t)gw * gh;

				rk_dmabuf_sync(&det->diff_dmabuf, true, true, false);
				ratio = compute_luma_diff(
					(const uint8_t *)det->diff_dmabuf.virt,
					det->prev, det->roi_mask, need,
					det->prev_len == need, use_roi,
					det->threshold, &samples, &changed);
				rk_dmabuf_sync(&det->diff_dmabuf, false, true, false);
				det->prev_len = need;
				used_rga_diff = true;
				det->diff_rga_checks++;
			} else if (!det->rga_diff_failed_logged) {
				det->rga_diff_failed_logged = true;
				fprintf(stderr,
					"rga2: luma diff blit failed (%d), falling back to CPU\n",
					rret);
			}
		}
	}

	if (!used_rga_diff) {
		unsigned int gw = (width + SAMPLE_STEP - 1) / SAMPLE_STEP;
		unsigned int gh = (height + SAMPLE_STEP - 1) / SAMPLE_STEP;
		size_t need = (size_t)gw * gh;
		unsigned int x, y;
		size_t pos = 0;

		ptr = mpp_buffer_get_ptr(buf);
		if (!ptr)
			return -EINVAL;
		if (detector_prepare_grid(det, width, height, gw, gh, false))
			return -ENOMEM;

		for (y = 0; y < height; y += SAMPLE_STEP) {
			const uint8_t *row = ptr + (size_t)y * hstride;

			for (x = 0; x < width; x += SAMPLE_STEP)
				det->cur[pos++] = row[x];
		}
		ratio = compute_luma_diff(det->cur, det->prev, det->roi_mask,
					  need, det->prev_len == need, use_roi,
					  det->threshold, &samples, &changed);
		det->prev_len = need;
	}

	det->diff_checks++;
	if (samples && ratio >= det->ratio_permille)
		diff_hit = true;

	if (det->warmup_remaining) {
		det->warmup_remaining--;
		if (det->verbose)
			printf("frame %ux%u stride=%ux%u warmup=%u diff_backend=%s\n",
			       width, height, hstride, vstride,
			       det->warmup_remaining,
			       used_rga_diff ? "rga2" : "cpu");
		return 0;
	}

	in_cooldown = (next_write > 0 && now_sec < next_write);

	if (det->mode == DET_RKNN && det->rknn) {
		bool run_npu = !in_cooldown && (!det->prefilter || diff_hit);

		if (run_npu &&
		    (det->last_npu_ms == 0 ||
		     now_ms - det->last_npu_ms >= det->npu_interval_ms)) {
			struct rknn_detection hits[RKNN_MAX_DETECTIONS];
			struct rknn_detection filtered[RKNN_MAX_DETECTIONS];
			struct rknn_detect_timing timing;
			unsigned int nr_hits = 0, nr_filt = 0, h;
			int rret;

			if (!ptr)
				ptr = mpp_buffer_get_ptr(buf);
			memset(&timing, 0, sizeof(timing));
			det->last_npu_ms = now_ms;
			rret = rknn_detector_detect_nv12_dmabuf(
				det->rknn, src_fd, ptr,
				width, height, hstride, vstride,
				hits, RKNN_MAX_DETECTIONS,
				&nr_hits, &timing);
			errno = 0;
			if (getpriority(PRIO_PROCESS, 0) < WORKER_NICE && errno == 0)
				lower_worker_threads_nice(WORKER_NICE);
			if (rret) {
				fprintf(stderr, "rknn: detect failed (%d)\n", rret);
			} else {
				det->npu_inferences++;
				det->last_pre_ms = timing.pre_ms;
				det->last_infer_ms = timing.npu_ms;
				det->last_used_rga = timing.used_rga;
				det->last_zero_copy = timing.zero_copy;
				for (h = 0; h < nr_hits; h++) {
					if (!det->use_native_cfg ||
					    ss_native_region_hit_box(&det->native_cfg,
								     hits[h].x1, hits[h].y1,
								     hits[h].x2, hits[h].y2,
								     width, height))
						filtered[nr_filt++] = hits[h];
				}
				if (nr_filt > 0) {
					*motion = true;
					det->hits_count++;
					det->last_hit_time = now_sec;
					rknn_detector_format_summary(filtered, nr_filt,
								     det->last_desc,
								     sizeof(det->last_desc));
					snprintf(det->last_hit_desc,
						 sizeof(det->last_hit_desc),
						 "%s", det->last_desc);
					if (det->capture_thumb)
						detector_capture_thumb(det, src_fd, ptr,
								       width, height,
								       hstride, vstride);
					printf("npu hit: %ux%u diff_ratio=%u pre=%.1fms(%s%s) npu=%.1fms total=%.1fms %s\n",
					       width, height, ratio,
					       timing.pre_ms,
					       timing.used_rga ? "rga2" : "cpu",
					       timing.zero_copy ? "/zc" : "",
					       timing.npu_ms, timing.total_ms,
					       det->last_desc);
				} else if (det->verbose) {
					printf("npu miss: %ux%u diff_ratio=%u pre=%.1fms(%s%s) npu=%.1fms total=%.1fms raw_hits=%u\n",
					       width, height, ratio,
					       timing.pre_ms,
					       timing.used_rga ? "rga2" : "cpu",
					       timing.zero_copy ? "/zc" : "",
					       timing.npu_ms, timing.total_ms,
					       nr_hits);
				}
			}
		} else if (det->verbose) {
			printf("frame %ux%u diff_ratio=%u prefilter=%u cooldown=%u diff=%s\n",
			       width, height, ratio, diff_hit ? 1 : 0,
			       in_cooldown ? 1 : 0,
			       used_rga_diff ? "rga2" : "cpu");
		}
	} else {
		if (diff_hit && !in_cooldown) {
			*motion = true;
			det->hits_count++;
			det->last_hit_time = now_sec;
			snprintf(det->last_desc, sizeof(det->last_desc),
				 "diff: ratio=%u/%u", ratio, det->ratio_permille);
			snprintf(det->last_hit_desc, sizeof(det->last_hit_desc),
				 "%s", det->last_desc);
			if (det->capture_thumb) {
				if (!ptr)
					ptr = mpp_buffer_get_ptr(buf);
				detector_capture_thumb(det, src_fd, ptr,
						       width, height,
						       hstride, vstride);
			}
		}
		if (det->verbose)
			printf("frame %ux%u stride=%ux%u samples=%u changed=%u ratio=%u motion=%u diff=%s\n",
			       width, height, hstride, vstride, samples, changed,
			       ratio, *motion ? 1 : 0,
			       used_rga_diff ? "rga2" : "cpu");
	}

	return 0;
}

static int decoder_drain(struct mpp_decoder *dec, struct detector *det,
			 time_t now_sec, time_t next_write, bool *motion)
{
	int i;

	for (i = 0; i < 16; i++) {
		MppFrame frame = NULL;
		MPP_RET ret;
		RK_S32 timeout = 0;
		bool frame_motion = false;
		int detector_ret;

		dec->mpi->control(dec->ctx, MPP_SET_OUTPUT_TIMEOUT, &timeout);
		ret = dec->mpi->decode_get_frame(dec->ctx, &frame);
		if (ret || !frame)
			break;

		if (mpp_frame_get_info_change(frame)) {
			ret = decoder_info_change(dec, frame);
			mpp_frame_deinit(&frame);
			if (ret)
				return ret;
			continue;
		} else {
			detector_ret = detector_frame(det, frame, now_sec,
						      next_write, &frame_motion);
			if (detector_ret) {
				mpp_frame_deinit(&frame);
				return detector_ret;
			}
			if (frame_motion)
				*motion = true;
		}

		mpp_frame_deinit(&frame);
	}

	return 0;
}

static int decoder_put(struct mpp_decoder *dec, const uint8_t *data, size_t len)
{
	MppPacket packet = NULL;
	MPP_RET ret;

	ret = mpp_packet_init(&packet, (void *)data, len);
	if (ret)
		return -EIO;

	mpp_packet_set_pos(packet, (void *)data);
	mpp_packet_set_length(packet, len);

	ret = dec->mpi->decode_put_packet(dec->ctx, packet);
	mpp_packet_deinit(&packet);
	if (ret)
		return -EAGAIN;

	return 0;
}

static int decoder_submit(struct mpp_decoder *dec, struct detector *det,
			  const uint8_t *data, size_t len,
			  time_t now_sec, time_t next_write, bool *motion)
{
	int attempt;

	for (attempt = 0; attempt < 200 && !stop_requested; attempt++) {
		int ret = decoder_put(dec, data, len);

		if (!ret) {
			dec->submitted = true;
			return decoder_drain(dec, det, now_sec, next_write, motion);
		}
		if (ret != -EAGAIN)
			return ret;

		ret = decoder_drain(dec, det, now_sec, next_write, motion);
		if (ret)
			return ret;
		usleep(1000);
	}

	return -EAGAIN;
}

static unsigned int pending_count(const struct pending_event *events)
{
	unsigned int count = 0;
	int i;

	for (i = 0; i < MAX_PENDING_EVENTS; i++)
		count += events[i].used ? 1 : 0;
	return count;
}

static void free_pending_all(struct pending_event *events)
{
	int i;

	for (i = 0; i < MAX_PENDING_EVENTS; i++)
		ss_jpeg_free(&events[i].thumb);
}

static int save_pending(const struct pending_event *events, const char *path,
			const char *camera_dir)
{
	char tmp[PATH_MAX];
	FILE *fp = NULL;
	int fd = -1;
	int i, n, ret = 0;

	if (!pending_count(events)) {
		if (unlink(path) < 0 && errno != ENOENT)
			return -errno;
		return 0;
	}

	n = snprintf(tmp, sizeof(tmp), "%s.tmp.XXXXXX", path);
	if (n < 0 || (size_t)n >= sizeof(tmp))
		return -ENAMETOOLONG;

	fd = mkstemp(tmp);
	if (fd < 0)
		return -errno;
	fp = fdopen(fd, "w");
	if (!fp) {
		ret = -errno;
		close(fd);
		goto out_unlink;
	}

	if (fprintf(fp, "%s\ncamera %s\n", PENDING_STATE_VERSION,
		    camera_dir) < 0) {
		ret = errno ? -errno : -EIO;
		goto out_close;
	}
	for (i = 0; i < MAX_PENDING_EVENTS; i++) {
		if (!events[i].used)
			continue;
		if (fprintf(fp, "%" PRIdMAX " %" PRIdMAX " %u\n",
			    (intmax_t)events[i].start,
			    (intmax_t)events[i].stop,
			    events[i].retries) < 0) {
			ret = errno ? -errno : -EIO;
			goto out_close;
		}
	}
	if (fflush(fp) == EOF || fsync(fd) < 0) {
		ret = -errno;
		goto out_close;
	}
	if (fclose(fp) == EOF) {
		fp = NULL;
		ret = -errno;
		goto out_unlink;
	}
	fp = NULL;
	if (rename(tmp, path) < 0) {
		ret = -errno;
		goto out_unlink;
	}
	return 0;

out_close:
	fclose(fp);
out_unlink:
	unlink(tmp);
	return ret;
}

static int load_pending(struct pending_event *events, const char *path,
			const char *camera_dir, unsigned int *loaded_count)
{
	struct pending_event loaded[MAX_PENDING_EVENTS] = { 0 };
	char line[SS_CAMERA_PATH_LEN + 32];
	FILE *fp;
	int fd, ret = 0;
	unsigned int nr = 0;

	*loaded_count = 0;
	fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return errno == ENOENT ? 0 : -errno;
	fp = fdopen(fd, "r");
	if (!fp) {
		ret = -errno;
		close(fd);
		return ret;
	}

	if (!fgets(line, sizeof(line), fp) ||
	    strcmp(line, PENDING_STATE_VERSION "\n")) {
		ret = -EINVAL;
		goto out;
	}
	if (!fgets(line, sizeof(line), fp) || strncmp(line, "camera ", 7)) {
		ret = -EINVAL;
		goto out;
	}
	line[strcspn(line, "\r\n")] = '\0';
	if (strcmp(line + 7, camera_dir)) {
		ret = -EXDEV;
		goto out;
	}

	while (fgets(line, sizeof(line), fp)) {
		intmax_t start, stop;
		unsigned int retries;
		char extra;

		if (sscanf(line, "%" SCNdMAX " %" SCNdMAX " %u %c",
			   &start, &stop, &retries, &extra) != 3 ||
		    start < 0 || stop <= start ||
		    (intmax_t)(time_t)start != start ||
		    (intmax_t)(time_t)stop != stop ||
		    retries > MAX_PENDING_RETRIES) {
			ret = -EINVAL;
			goto out;
		}
		if (nr >= MAX_PENDING_EVENTS) {
			ret = -ENOSPC;
			goto out;
		}
		loaded[nr].start = (time_t)start;
		loaded[nr].stop = (time_t)stop;
		loaded[nr].retries = retries;
		loaded[nr].used = true;
		/* DB row was already written immediately when detected; only RecLog needs flush */
		loaded[nr].db_written = true;
		snprintf(loaded[nr].desc, sizeof(loaded[nr].desc),
			 "ss_mpp_motiond:restored");
		nr++;
	}
	if (ferror(fp)) {
		ret = -EIO;
		goto out;
	}

	memcpy(events, loaded, sizeof(loaded));
	*loaded_count = nr;
out:
	fclose(fp);
	return ret;
}

static int mark_motion(const char *camera_dir, int camera_id,
		       const struct options *opt,
		       struct pending_event *ev)
{
	struct ss_reclog_result results[MAX_RESULTS];
	unsigned int nr = 0;
	int ret, i;

	ret = ss_reclog_mark_range(camera_dir, ev->start, ev->stop, false,
				   opt->dry_run, results, MAX_RESULTS, &nr);
	if (ret != -ERANGE || ev->retries == 0 || opt->verbose) {
		printf("[cam %d] motion event start=%ld stop=%ld dry_run=%u ret=%d desc=\"%s\"\n",
		       camera_id, (long)ev->start, (long)ev->stop,
		       opt->dry_run ? 1 : 0, ret, ev->desc);
		for (i = 0; i < (int)nr; i++) {
			printf("  reclog %s exists=%u touched=%u recorded=%u skipped=%u changed=%u err=%d\n",
			       results[i].path, results[i].exists, results[i].touched,
			       results[i].recorded, results[i].skipped,
			       results[i].changed, results[i].err);
		}
	}

	if (!ret && !opt->reclog_only && !ev->db_written && camera_id >= 0) {
		char token[64] = "";
		int dbret = ss_event_db_insert_motion(opt->detection_db,
						      camera_dir, camera_id,
						      ev->start, ev->stop,
						      ev->desc,
						      ev->thumb.data ? &ev->thumb : NULL,
						      opt->dry_run,
						      token, sizeof(token));
		if (!dbret) {
			ev->db_written = true;
			printf("  event_db cam_id=%d start=%ld stop=%ld thumb=%s dry_run=%u\n",
			       camera_id, (long)ev->start, (long)ev->stop,
			       token[0] ? token : "none",
			       opt->dry_run ? 1 : 0);
		} else {
			fprintf(stderr, "  event_db insert warning (%d)\n", dbret);
		}
	}

	return ret;
}

static int queue_motion(struct pending_event *events, const char *camera_dir,
			int camera_id, const struct options *opt, time_t now,
			unsigned int duration, const char *desc,
			struct ss_jpeg_buf *thumb)
{
	int i;

	for (i = 0; i < MAX_PENDING_EVENTS; i++) {
		if (events[i].used)
			continue;
		events[i].start = now > (time_t)duration ? now - duration : now;
		events[i].stop = now;
		events[i].next_try = 0;
		events[i].retries = 0;
		events[i].used = true;
		events[i].db_written = false;
		snprintf(events[i].desc, sizeof(events[i].desc), "%s",
			 (desc && *desc) ? desc : "ss_mpp_motiond");
		ss_jpeg_free(&events[i].thumb);
		if (thumb && thumb->data && thumb->len) {
			events[i].thumb = *thumb;
			memset(thumb, 0, sizeof(*thumb));
		}

		/* Write event + thumbnail to detection_event.db immediately so UI shows it right away */
		if (!opt->reclog_only && camera_id >= 0) {
			char token[64] = "";
			int dbret = ss_event_db_insert_motion(
				opt->detection_db, camera_dir, camera_id,
				events[i].start, events[i].stop,
				events[i].desc,
				events[i].thumb.data ? &events[i].thumb : NULL,
				opt->dry_run, token, sizeof(token));
			if (!dbret) {
				events[i].db_written = true;
				ss_jpeg_free(&events[i].thumb);
				printf("[cam %d] event_db immediate start=%ld stop=%ld thumb=%s dry_run=%u\n",
				       camera_id, (long)events[i].start,
				       (long)events[i].stop,
				       token[0] ? token : "none",
				       opt->dry_run ? 1 : 0);
			} else {
				fprintf(stderr,
					"[cam %d] immediate event_db insert warning (%d), will retry on flush\n",
					camera_id, dbret);
			}
		}
		return 0;
	}

	return -ENOSPC;
}

static bool retryable_mark_error(int ret)
{
	return ret == -ENOENT || ret == -ERANGE;
}

static unsigned int retry_delay(unsigned int retries)
{
	unsigned int shift = retries > 3 ? 2 : retries - 1;
	unsigned int delay = 5U << shift;

	return delay > 15 ? 15 : delay;
}

static int flush_pending(struct pending_event *events, const char *camera_dir,
			 int camera_id, const char *state_path,
			 const struct options *opt, time_t now)
{
	bool dirty = false;
	int fatal = 0;
	int i;

	for (i = 0; i < MAX_PENDING_EVENTS; i++) {
		int ret;

		if (!events[i].used ||
		    now < events[i].stop + (time_t)opt->write_lag ||
		    now < events[i].next_try)
			continue;

		ret = mark_motion(camera_dir, camera_id, opt, &events[i]);
		if (!ret) {
			ss_jpeg_free(&events[i].thumb);
			events[i].used = false;
			dirty = true;
			continue;
		}
		if (!retryable_mark_error(ret)) {
			fatal = ret;
			break;
		}
		if (events[i].retries >= MAX_PENDING_RETRIES) {
			fprintf(stderr,
				"[cam %d] dropping stale RecLog retry start=%ld stop=%ld\n",
				camera_id, (long)events[i].start, (long)events[i].stop);
			ss_jpeg_free(&events[i].thumb);
			events[i].used = false;
			dirty = true;
			continue;
		}
		events[i].retries++;
		events[i].next_try = now + retry_delay(events[i].retries);
		dirty = true;
	}

	if (dirty && !opt->dry_run) {
		int ret = save_pending(events, state_path, camera_dir);

		if (ret)
			return ret;
	}
	return fatal;
}

static int resolve_camera(const struct options *opt, char *camera_dir,
			  size_t len, int *stream_group, int *camera_id)
{
	struct ss_camera cams[MAX_CAMERAS];
	unsigned int nr = 0;
	int idx = -1, ret;

	ret = ss_camera_discover(cams, MAX_CAMERAS, &nr);
	if (ret)
		return ret;
	if (opt->map_path) {
		ret = ss_camera_apply_group_map(cams, nr, opt->map_path);
		if (ret)
			return ret;
	}

	if (opt->camera_dir) {
		idx = ss_camera_find_path(cams, nr, opt->camera_dir);
		if (idx < 0) {
			snprintf(camera_dir, len, "%s", opt->camera_dir);
			*stream_group = opt->camera_group;
			*camera_id = opt->camera_id;
			return (*stream_group >= 0 || *camera_id >= 0) ? 0 : -ENXIO;
		}
	} else if (opt->camera_id >= 0) {
		idx = ss_camera_find(cams, nr, opt->camera_id, NULL, -1);
	} else if (opt->camera_name) {
		idx = ss_camera_find(cams, nr, -1, opt->camera_name, -1);
	} else {
		idx = ss_camera_find(cams, nr, -1, NULL, opt->camera_group);
	}

	if (idx < 0)
		return -ENOENT;

	snprintf(camera_dir, len, "%s", cams[idx].camera_dir);
	*stream_group = opt->camera_group >= 0 ? opt->camera_group : cams[idx].group;
	*camera_id = opt->camera_id >= 0 ? opt->camera_id : cams[idx].id;
	if (*stream_group < 0 && *camera_id < 0)
		return -ENXIO;
	return 0;
}

static const char *runtime_state_dir(void)
{
	static char fallback_dir[128];
	struct stat st;

	if (stat(RUNTIME_TMPFS_DIR, &st) == 0 && S_ISDIR(st.st_mode) &&
	    access(RUNTIME_TMPFS_DIR, W_OK | X_OK) == 0)
		return RUNTIME_TMPFS_DIR;
	if (mkdir(RUNTIME_TMPFS_DIR, 0755) == 0) {
		chmod(RUNTIME_TMPFS_DIR, 0755);
		return RUNTIME_TMPFS_DIR;
	}

	snprintf(fallback_dir, sizeof(fallback_dir), "/tmp/rk-npu-motion-%u",
		 (unsigned int)geteuid());
	if (stat(fallback_dir, &st) == 0 && S_ISDIR(st.st_mode) &&
	    access(fallback_dir, W_OK | X_OK) == 0)
		return fallback_dir;
	if (mkdir(fallback_dir, 0755) == 0) {
		chmod(fallback_dir, 0755);
		return fallback_dir;
	}
	return "/var/tmp";
}

static void rotate_active_log_if_large(const char *path)
{
	struct stat st;
	char old_path[PATH_MAX + 8];
	uint8_t buf[32768];
	int src_fd, dst_fd;
	ssize_t n;
	bool copy_ok = true;

	if (!path || !*path)
		return;
	if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) ||
	    (size_t)st.st_size < LOG_ROTATE_BYTES)
		return;
	if (snprintf(old_path, sizeof(old_path), "%s.old", path) >=
	    (int)sizeof(old_path))
		return;

	fflush(stdout);
	fflush(stderr);

	src_fd = open(path, O_RDWR | O_CLOEXEC);
	if (src_fd < 0)
		return;
	dst_fd = open(old_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (dst_fd < 0) {
		close(src_fd);
		return;
	}

	while ((n = read(src_fd, buf, sizeof(buf))) > 0) {
		size_t off = 0;

		while (off < (size_t)n) {
			ssize_t w = write(dst_fd, buf + off, (size_t)n - off);

			if (w < 0) {
				if (errno == EINTR)
					continue;
				copy_ok = false;
				break;
			}
			off += (size_t)w;
		}
		if (!copy_ok)
			break;
	}
	if (n < 0)
		copy_ok = false;
	close(dst_fd);

	if (copy_ok && ftruncate(src_fd, 0) == 0) {
		close(src_fd);
		printf("log rotated in-place: %s (%lld bytes -> %s)\n",
		       path, (long long)st.st_size, old_path);
		return;
	}
	close(src_fd);
}

static void worker_stat_path(int cam_id, char *buf, size_t len)
{
	snprintf(buf, len, "%s/ss_mpp_motiond.cam%d.stat",
		 runtime_state_dir(), cam_id);
}

static void worker_write_stat(int cam_id, const struct mpp_decoder *dec,
			      const struct detector *det,
			      const struct options *opt)
{
	char path[PATH_MAX], tmp[PATH_MAX + 32];
	FILE *fp;
	float eff_conf;

	if (cam_id < 0)
		return;

	worker_stat_path(cam_id, path, sizeof(path));
	snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid());
	fp = fopen(tmp, "w");
	if (!fp)
		return;

	eff_conf = (!opt->conf_explicit && det->use_native_cfg) ?
		   ss_native_conf_from_sensitivity(det->native_cfg.sensitivity) :
		   opt->conf_threshold;

	fprintf(fp,
		"pid=%d\n"
		"updated=%ld\n"
		"codec=%s\n"
		"width=%u\n"
		"height=%u\n"
		"rga_diff=%d\n"
		"rga_pre=%d\n"
		"zero_copy=%d\n"
		"frames=%" PRIu64 "\n"
		"diff_checks=%" PRIu64 "\n"
		"diff_rga=%" PRIu64 "\n"
		"npu_inferences=%" PRIu64 "\n"
		"hits=%" PRIu64 "\n"
		"last_pre_ms=%.2f\n"
		"last_infer_ms=%.2f\n"
		"last_hit_time=%ld\n"
		"conf=%.2f\n"
		"ratio=%u\n"
		"last_hit_desc=%s\n",
		(int)getpid(), (long)time(NULL),
		dec->ctx ? codec_name(dec->codec) : "wait",
		det->last_width, det->last_height,
		det->diff_rga_checks > 0 || (det->rga && det->diff_dmabuf.fd >= 0) ? 1 : 0,
		det->last_used_rga || (det->rknn && rknn_detector_rga_ctx(det->rknn) != NULL) ? 1 : 0,
		det->last_zero_copy || (det->rknn && rknn_detector_is_zero_copy(det->rknn)) ? 1 : 0,
		det->frames, det->diff_checks, det->diff_rga_checks,
		det->npu_inferences, det->hits_count,
		det->last_pre_ms, det->last_infer_ms,
		(long)det->last_hit_time,
		eff_conf, det->ratio_permille,
		det->last_hit_desc);
	fclose(fp);
	chmod(tmp, 0644);
	if (rename(tmp, path) < 0)
		unlink(tmp);
}

static int run_camera_worker(const struct options *opt, const char *camera_dir,
			     int camera_id, int stream_group,
			     const char *state_path)
{
	struct shm_seg segs[MAX_SEGMENTS];
	struct shm_stream_map smap;
	struct frame_info frames[MAX_STREAM_SLOTS];
	struct mpp_decoder dec;
	struct detector det;
	struct pending_event pending[MAX_PENDING_EVENTS] = { 0 };
	uint8_t *payload_buf = NULL;
	size_t payload_cap = 0;
	unsigned long long first_key = 0;
	unsigned long long end = 0;
	unsigned int slots = 0;
	enum stream_codec active_codec = opt->codec;
	uint64_t last_timestamp = 0;
	uint32_t last_serial = 0;
	uint64_t last_frame_ms = monotonic_ms_u64();
	uint64_t last_decoded_frames = 0;
	time_t next_write = 0;
	time_t last_cfg_reload = 0;
	time_t last_shm_verify = 0;
	time_t last_stat_write = 0;
	char stat_file[PATH_MAX] = "";
	bool have_timestamp = false;
	bool have_serial = false;
	bool baseline_set = false;
	bool started = false;
	int ret = 0;
	int i;

	memset(&smap, 0, sizeof(smap));
	memset(&dec, 0, sizeof(dec));
	memset(&det, 0, sizeof(det));
	det.mode = opt->detector_mode;
	if (det.mode == DET_AUTO)
		det.mode = opt->model_path ? DET_RKNN : DET_DIFF;
	det.threshold = opt->threshold;
	det.ratio_permille = opt->ratio_permille;
	det.diff_interval_ms = opt->diff_interval_ms;
	det.npu_interval_ms = opt->npu_interval_ms;
	det.prefilter = !opt->no_prefilter;
	det.disable_rga = opt->no_rga;
	det.capture_thumb = !opt->reclog_only && !opt->dry_run;
	det.verbose = opt->verbose;
	det.force_detect = opt->force_detect;
	det.warmup_remaining = DETECTOR_WARMUP_SAMPLES;

	if (det.mode == DET_RKNN) {
		struct rknn_detector_config rcfg = {
			.model_path = opt->model_path,
			.lib_path = opt->rknn_lib,
			.classes_spec = opt->classes_spec,
			.conf_threshold = opt->conf_threshold,
			.nms_threshold = opt->nms_threshold,
			.disable_rga = opt->no_rga,
			.verbose = opt->verbose,
		};

		ret = rknn_detector_init(&det.rknn, &rcfg);
		if (ret) {
			fprintf(stderr, "[cam %d] failed to init RKNN NPU detector: %d\n",
				camera_id, ret);
			return ret;
		}
	}
	lower_worker_threads_nice(WORKER_NICE);
	detector_init_rga(&det);

	if (opt->use_native_cfg && camera_id >= 0) {
		struct ss_native_cam_cfg ncfg;

		if (!ss_native_load_camera(opt->system_db, camera_id, &ncfg)) {
			apply_native_cfg_to_detector(&det, opt, &ncfg, true);
			last_cfg_reload = time(NULL);
		}
	}

	if (!opt->dry_run) {
		unsigned int loaded = 0;

		ret = load_pending(pending, state_path, camera_dir, &loaded);
		if (ret) {
			fprintf(stderr, "[cam %d] failed to load pending state %s: %d\n",
				camera_id, state_path, ret);
			detector_cleanup(&det);
			return ret;
		}
		if (loaded)
			printf("[cam %d] loaded %u pending motion events from %s\n",
			       camera_id, loaded, state_path);
		for (i = 0; i < MAX_PENDING_EVENTS; i++) {
			time_t event_next_write;

			if (!pending[i].used)
				continue;
			event_next_write = pending[i].stop +
				(time_t)opt->cooldown;
			if (event_next_write > next_write)
				next_write = event_next_write;
		}
	}

	if (active_codec != CODEC_AUTO) {
		ret = decoder_init(&dec, active_codec, opt->bootstrap_cache);
		if (ret) {
			print_decoder_init_hint();
			goto out_cleanup;
		}
	}

	if (opt->seconds)
		end = (unsigned long long)time(NULL) + opt->seconds;

	while (!stop_requested &&
	       (!end || (unsigned long long)time(NULL) < end)) {
		int nr;
		bool discard_bootstrap_tail = false;
		bool immediate_retry = false;
		bool refreshed_in_loop = false;
		time_t loop_now = time(NULL);

		if (opt->use_native_cfg && camera_id >= 0 &&
		    loop_now - last_cfg_reload >= NATIVE_CFG_RELOAD_SEC) {
			struct ss_native_cam_cfg ncfg;

			last_cfg_reload = loop_now;
			if (!ss_native_load_camera(opt->system_db, camera_id, &ncfg))
				apply_native_cfg_to_detector(&det, opt, &ncfg, true);
		}

		if (!first_key) {
			enum stream_codec grp_codec = CODEC_AUTO;
			int n = read_segments(segs, MAX_SEGMENTS);

			if (n < 0) {
				ret = n;
				break;
			}
			ret = select_group(segs, n, stream_group, camera_id,
					   &first_key, &slots, &grp_codec);
			if (ret) {
				if (opt->auto_mode) {
					ret = 0;
					usleep(500000);
					continue;
				}
				fprintf(stderr, "[cam %d] stream group %d not found\n",
					camera_id, stream_group);
				break;
			}
			if (shm_stream_attach(segs, n, first_key, slots, &smap)) {
				first_key = 0;
				slots = 0;
				usleep(100000);
				continue;
			}
			last_shm_verify = loop_now;
			last_frame_ms = monotonic_ms_u64();
			if (!dec.ctx && opt->codec == CODEC_AUTO &&
			    grp_codec != CODEC_AUTO) {
				active_codec = grp_codec;
				ret = decoder_init(&dec, active_codec,
						   opt->bootstrap_cache);
				if (ret) {
					print_decoder_init_hint();
					break;
				}
			}
		} else if (loop_now - last_shm_verify >= SHM_VERIFY_SEC) {
			last_shm_verify = loop_now;
			shm_stream_refresh_slots(&smap, camera_id, true);
			if (!shm_stream_alive(&smap)) {
				shm_stream_detach(&smap);
				first_key = 0;
				slots = 0;
				last_timestamp = 0;
				have_timestamp = false;
				have_serial = false;
				baseline_set = false;
				started = false;
				last_frame_ms = monotonic_ms_u64();
				detector_reset_diff(&det);
				if (dec.ctx) {
					dec.mpi->reset(dec.ctx);
					dec.submitted = false;
				}
				usleep(20000);
				continue;
			}
		}

		nr = shm_stream_collect(&smap, last_timestamp,
					baseline_set && have_timestamp,
					frames, MAX_STREAM_SLOTS);
		if (!baseline_set && nr > 0) {
			baseline_set = true;
			if (opt->bootstrap_cache) {
				discard_bootstrap_tail = true;
				if (opt->verbose)
					printf("[cam %d] bootstrapping from cached keyframe\n",
					       camera_id);
			} else {
				last_timestamp = frame_timestamp(&frames[nr - 1]);
				have_timestamp = true;
			}
			if (!opt->bootstrap_cache) {
				usleep(20000);
				continue;
			}
		}
		for (i = 0; i < nr; i++) {
			struct frame_info *fi = &frames[i];
			size_t payload_len = 0;
			bool motion = false;
			bool keyframe = fi->is_keyframe;
			uint64_t timestamp = frame_timestamp(fi);
			time_t now;
			int submit_ret;

			if (have_timestamp && timestamp <= last_timestamp)
				continue;

			if (!started) {
				if (!keyframe) {
					last_timestamp = timestamp;
					have_timestamp = true;
					continue;
				}
				if (!dec.ctx) {
					active_codec = fi->detected_codec != CODEC_AUTO ?
						       fi->detected_codec : CODEC_HEVC;
					ret = decoder_init(&dec, active_codec,
							   opt->bootstrap_cache);
					if (ret) {
						print_decoder_init_hint();
						stop_requested = 1;
						break;
					}
				} else if (opt->codec == CODEC_AUTO &&
					   fi->detected_codec != CODEC_AUTO &&
					   fi->detected_codec != dec.codec) {
					printf("[cam %d] codec switched %s -> %s, reinitializing MPP\n",
					       camera_id, codec_name(dec.codec),
					       codec_name(fi->detected_codec));
					decoder_deinit(&dec);
					ret = decoder_init(&dec, fi->detected_codec,
							   opt->bootstrap_cache);
					if (ret) {
						print_decoder_init_hint();
						stop_requested = 1;
						break;
					}
				}
				started = true;
			} else if (discard_bootstrap_tail && !keyframe) {
				last_timestamp = timestamp;
				have_timestamp = true;
				continue;
			}
			if (started && have_serial &&
			    fi->hdr.serial != last_serial + 1 && !keyframe) {
				/*
				 * Before resetting rkvdec2, check if sscamerad resized any
				 * SHM slot in place (IPC_RMID + shmget under same key).
				 * If reattached, re-collect immediately to recover the missing frame.
				 */
				if (!refreshed_in_loop &&
				    shm_stream_refresh_slots(&smap, camera_id, true) > 0) {
					refreshed_in_loop = true;
					immediate_retry = true;
					break;
				}
				if (opt->verbose)
					printf("[cam %d] gap %u -> %u, resetting decoder\n",
					       camera_id, last_serial, fi->hdr.serial);
				/* Frame gap detected: wait for next keyframe so rkvdec2 never gets broken refs */
				started = false;
				have_serial = false;
				if (dec.ctx) {
					dec.mpi->reset(dec.ctx);
					dec.submitted = false;
				}
				last_timestamp = timestamp;
				have_timestamp = true;
				continue;
			}
			if (!dec.ctx)
				continue;
			if (copy_frame_payload_mapped(&smap, fi,
						      &payload_buf, &payload_cap,
						      &payload_len)) {
				if (!refreshed_in_loop &&
				    shm_stream_refresh_slots(&smap, camera_id, true) > 0) {
					refreshed_in_loop = true;
					immediate_retry = true;
					break;
				}
				if (opt->verbose)
					printf("[cam %d] copy_frame_payload failed ser=%u\n",
					       camera_id, fi->hdr.serial);
				if (started) {
					started = false;
					have_serial = false;
					if (dec.ctx) {
						dec.mpi->reset(dec.ctx);
						dec.submitted = false;
					}
				}
				continue;
			}

			now = time(NULL);
			submit_ret = decoder_submit(&dec, &det, payload_buf,
						    payload_len, now,
						    next_write, &motion);
			if (submit_ret == -EAGAIN)
				break;
			if (submit_ret) {
				fprintf(stderr, "[cam %d] decoder submit failed: %d\n",
					camera_id, submit_ret);
				ret = submit_ret;
				stop_requested = 1;
				break;
			}
			last_timestamp = timestamp;
			have_timestamp = true;
			last_serial = fi->hdr.serial;
			have_serial = true;

			if (motion && now >= next_write) {
				ret = queue_motion(pending, camera_dir, camera_id,
						   opt, now, opt->event_seconds,
						   det.last_desc, &det.last_thumb);
				if (!ret) {
					if (!opt->dry_run)
						ret = save_pending(pending, state_path,
								   camera_dir);
					if (ret) {
						fprintf(stderr,
							"[cam %d] failed to save pending state %s: %d\n",
							camera_id, state_path, ret);
						stop_requested = 1;
						break;
					}
					printf("[cam %d] queued motion start=%ld stop=%ld desc=\"%s\"\n",
					       camera_id,
					       (long)(now - opt->event_seconds),
					       (long)now, det.last_desc);
					next_write = now + opt->cooldown;
				} else {
					fprintf(stderr, "[cam %d] motion queue full\n",
						camera_id);
					stop_requested = 1;
					break;
				}
			}
		}
		if (ret)
			break;
		if (camera_id >= 0 && loop_now - last_stat_write >= 1) {
			last_stat_write = loop_now;
			worker_write_stat(camera_id, &dec, &det, opt);
		}
		ret = flush_pending(pending, camera_dir, camera_id, state_path,
				    opt, time(NULL));
		if (ret) {
			fprintf(stderr, "[cam %d] failed to flush pending motion events: %d\n",
				camera_id, ret);
			break;
		}

		{
			uint64_t now_ms = monotonic_ms_u64();
			uint64_t stall_limit_ms = started ? 20000ULL : 40000ULL;

			if (det.frames != last_decoded_frames) {
				last_decoded_frames = det.frames;
				last_frame_ms = now_ms;
			} else if (first_key && now_ms - last_frame_ms >= stall_limit_ms) {
				fprintf(stderr,
					"[cam %d] stream stalled (%s, %llums); rediscovering SHM\n",
					camera_id, started ? "no-frames" : "no-keyframe",
					(unsigned long long)(now_ms - last_frame_ms));
				shm_stream_detach(&smap);
				first_key = 0;
				slots = 0;
				last_timestamp = 0;
				have_timestamp = false;
				have_serial = false;
				baseline_set = false;
				started = false;
				last_frame_ms = now_ms;
				detector_reset_diff(&det);
				if (dec.ctx) {
					dec.mpi->reset(dec.ctx);
					dec.submitted = false;
				}
			}
		}

		if (!immediate_retry)
			usleep(nr > 0 ? POLL_SLEEP_ACTIVE_US : POLL_SLEEP_IDLE_US);
	}

	printf("[cam %d] stats: decoded_frames=%" PRIu64 " diff_checks=%" PRIu64 "(rga=%" PRIu64 ") npu_inferences=%" PRIu64 "\n",
	       camera_id, det.frames, det.diff_checks, det.diff_rga_checks,
	       det.npu_inferences);

out_cleanup:
	if (camera_id >= 0) {
		worker_stat_path(camera_id, stat_file, sizeof(stat_file));
		unlink(stat_file);
	}
	free(payload_buf);
	shm_stream_detach(&smap);
	free_pending_all(pending);
	detector_cleanup(&det);
	decoder_deinit(&dec);
	return ret;
}

struct worker_stat {
	int pid;
	long updated;
	char codec[16];
	unsigned int width;
	unsigned int height;
	int rga_diff;
	int rga_pre;
	int zero_copy;
	uint64_t frames;
	uint64_t diff_checks;
	uint64_t diff_rga;
	uint64_t npu_inferences;
	uint64_t hits;
	double last_pre_ms;
	double last_infer_ms;
	long last_hit_time;
	double conf;
	unsigned int ratio;
	char last_hit_desc[EVENT_DESC_LEN];
};

static bool parse_bool_val(const char *s, bool *out)
{
	if (!strcmp(s, "1") || !strcasecmp(s, "true") ||
	    !strcasecmp(s, "yes") || !strcasecmp(s, "on")) {
		*out = true;
		return true;
	}
	if (!strcmp(s, "0") || !strcasecmp(s, "false") ||
	    !strcasecmp(s, "no") || !strcasecmp(s, "off")) {
		*out = false;
		return true;
	}
	return false;
}

static bool cam_id_in_csv(const char *csv, int cam_id)
{
	const char *p = csv;

	if (!csv || !*csv || cam_id < 0)
		return false;

	while (*p) {
		const char *tok_start, *tok_end;
		size_t tok_len;

		while (*p && (isspace((unsigned char)*p) || *p == ','))
			p++;
		if (!*p)
			break;
		tok_start = p;
		while (*p && *p != ',')
			p++;
		tok_end = p;
		while (tok_end > tok_start && isspace((unsigned char)tok_end[-1]))
			tok_end--;
		tok_len = (size_t)(tok_end - tok_start);
		if (tok_len == 0)
			continue;
		if ((tok_len == 3 && !strncasecmp(tok_start, "all", 3)) ||
		    (tok_len == 1 && tok_start[0] == '*'))
			return true;
		if (tok_len < 16) {
			char buf[16];
			char *end = NULL;
			long v;

			memcpy(buf, tok_start, tok_len);
			buf[tok_len] = '\0';
			errno = 0;
			v = strtol(buf, &end, 10);
			if (!errno && end != buf && !*end && v == cam_id)
				return true;
		}
	}
	return false;
}

static enum cam_policy get_cam_policy(const struct options *opt, int cam_id)
{
	if (cam_id_in_csv(opt->exclude_cams_buf, cam_id))
		return CAM_POLICY_EXCLUDE;
	if (cam_id_in_csv(opt->force_cams_buf, cam_id))
		return CAM_POLICY_FORCE;
	return CAM_POLICY_AUTO;
}

static const char *cam_policy_name(enum cam_policy pol)
{
	switch (pol) {
	case CAM_POLICY_FORCE:
		return "force";
	case CAM_POLICY_EXCLUDE:
		return "exclude";
	default:
		return "auto";
	}
}

static int load_config_file(const char *path, struct options *opt)
{
	FILE *fp;
	char line[512];

	if (!path || !*path)
		return 0;

	fp = fopen(path, "r");
	if (!fp)
		return errno == ENOENT ? 0 : -errno;

	while (fgets(line, sizeof(line), fp)) {
		char *p = line, *eq, *k, *v, *end;
		unsigned int uval;
		float fval;
		bool bval;

		while (*p && isspace((unsigned char)*p))
			p++;
		if (!*p || *p == '#' || *p == ';')
			continue;
		eq = strchr(p, '=');
		if (!eq)
			continue;
		*eq = '\0';
		k = p;
		end = eq - 1;
		while (end >= k && isspace((unsigned char)*end))
			*end-- = '\0';
		v = eq + 1;
		while (*v && isspace((unsigned char)*v))
			v++;
		end = v + strlen(v) - 1;
		while (end >= v && isspace((unsigned char)*end))
			*end-- = '\0';
		if (!*k)
			continue;

		if (!strcmp(k, "enabled") && parse_bool_val(v, &bval)) {
			opt->enabled = bval;
		} else if (!strcmp(k, "detector")) {
			if (!strcmp(v, "auto"))
				opt->detector_mode = DET_AUTO;
			else if (!strcmp(v, "rknn") || !strcmp(v, "npu"))
				opt->detector_mode = DET_RKNN;
			else if (!strcmp(v, "diff"))
				opt->detector_mode = DET_DIFF;
		} else if (!strcmp(k, "classes")) {
			if (*v) {
				snprintf(opt->classes_buf, sizeof(opt->classes_buf), "%s", v);
				opt->classes_spec = opt->classes_buf;
			} else {
				opt->classes_buf[0] = '\0';
				opt->classes_spec = NULL;
			}
		} else if (!strcmp(k, "use_native_cfg") && parse_bool_val(v, &bval)) {
			opt->use_native_cfg = bval;
		} else if (!strcmp(k, "prefilter") && parse_bool_val(v, &bval)) {
			opt->no_prefilter = !bval;
		} else if (!strcmp(k, "rga") && parse_bool_val(v, &bval)) {
			opt->no_rga = !bval;
		} else if (!strcmp(k, "diff_interval_ms") && !parse_uint(v, &uval)) {
			if (uval <= 10000)
				opt->diff_interval_ms = uval;
		} else if (!strcmp(k, "npu_interval_ms") && !parse_uint(v, &uval)) {
			if (uval <= 60000)
				opt->npu_interval_ms = uval;
		} else if (!strcmp(k, "threshold") && !parse_uint(v, &uval)) {
			if (uval >= 1 && uval <= 255)
				opt->threshold = uval;
		} else if (!strcmp(k, "ratio_permille") && !parse_uint(v, &uval)) {
			if (uval >= 1 && uval <= 1000)
				opt->ratio_permille = uval;
		} else if (!strcmp(k, "ratio_explicit") && parse_bool_val(v, &bval)) {
			opt->ratio_explicit = bval;
		} else if (!strcmp(k, "conf_threshold") && !parse_float_arg(v, &fval)) {
			if (fval > 0.05f && fval < 0.99f)
				opt->conf_threshold = fval;
		} else if (!strcmp(k, "conf_explicit") && parse_bool_val(v, &bval)) {
			opt->conf_explicit = bval;
		} else if (!strcmp(k, "nms_threshold") && !parse_float_arg(v, &fval)) {
			if (fval > 0.05f && fval < 0.99f)
				opt->nms_threshold = fval;
		} else if (!strcmp(k, "event_seconds") && !parse_uint(v, &uval)) {
			if (uval >= 1 && uval <= 300)
				opt->event_seconds = uval;
		} else if (!strcmp(k, "cooldown") && !parse_uint(v, &uval)) {
			if (uval <= 3600)
				opt->cooldown = uval;
		} else if (!strcmp(k, "write_lag") && !parse_uint(v, &uval)) {
			if (uval <= 600)
				opt->write_lag = uval;
		} else if (!strcmp(k, "reclog_only") && parse_bool_val(v, &bval)) {
			opt->reclog_only = bval;
		} else if (!strcmp(k, "verbose") && parse_bool_val(v, &bval)) {
			opt->verbose = bval;
		} else if (!strcmp(k, "force_cams")) {
			snprintf(opt->force_cams_buf, sizeof(opt->force_cams_buf), "%s", v);
		} else if (!strcmp(k, "exclude_cams")) {
			snprintf(opt->exclude_cams_buf, sizeof(opt->exclude_cams_buf), "%s", v);
		}
	}

	fclose(fp);
	return 0;
}

static bool read_worker_stat(int cam_id, struct worker_stat *st)
{
	char path[PATH_MAX], line[256];
	FILE *fp;

	memset(st, 0, sizeof(*st));
	snprintf(st->codec, sizeof(st->codec), "wait");
	worker_stat_path(cam_id, path, sizeof(path));
	fp = fopen(path, "r");
	if (!fp)
		return false;

	while (fgets(line, sizeof(line), fp)) {
		char *eq = strchr(line, '=');
		char *v;

		if (!eq)
			continue;
		*eq = '\0';
		v = eq + 1;
		v[strcspn(v, "\r\n")] = '\0';

		if (!strcmp(line, "pid")) st->pid = atoi(v);
		else if (!strcmp(line, "updated")) st->updated = atol(v);
		else if (!strcmp(line, "codec")) snprintf(st->codec, sizeof(st->codec), "%s", v);
		else if (!strcmp(line, "width")) st->width = (unsigned int)strtoul(v, NULL, 10);
		else if (!strcmp(line, "height")) st->height = (unsigned int)strtoul(v, NULL, 10);
		else if (!strcmp(line, "rga_diff")) st->rga_diff = atoi(v);
		else if (!strcmp(line, "rga_pre")) st->rga_pre = atoi(v);
		else if (!strcmp(line, "zero_copy")) st->zero_copy = atoi(v);
		else if (!strcmp(line, "frames")) st->frames = strtoull(v, NULL, 10);
		else if (!strcmp(line, "diff_checks")) st->diff_checks = strtoull(v, NULL, 10);
		else if (!strcmp(line, "diff_rga")) st->diff_rga = strtoull(v, NULL, 10);
		else if (!strcmp(line, "npu_inferences")) st->npu_inferences = strtoull(v, NULL, 10);
		else if (!strcmp(line, "hits")) st->hits = strtoull(v, NULL, 10);
		else if (!strcmp(line, "last_pre_ms")) st->last_pre_ms = atof(v);
		else if (!strcmp(line, "last_infer_ms")) st->last_infer_ms = atof(v);
		else if (!strcmp(line, "last_hit_time")) st->last_hit_time = atol(v);
		else if (!strcmp(line, "conf")) st->conf = atof(v);
		else if (!strcmp(line, "ratio")) st->ratio = (unsigned int)strtoul(v, NULL, 10);
		else if (!strcmp(line, "last_hit_desc")) snprintf(st->last_hit_desc, sizeof(st->last_hit_desc), "%s", v);
	}
	fclose(fp);
	return true;
}

static void json_write_escaped(FILE *fp, const char *s)
{
	fputc('"', fp);
	if (s) {
		for (; *s; s++) {
			unsigned char c = (unsigned char)*s;
			if (c == '"' || c == '\\') {
				fputc('\\', fp);
				fputc(c, fp);
			} else if (c == '\n') {
				fputs("\\n", fp);
			} else if (c == '\r') {
				fputs("\\r", fp);
			} else if (c == '\t') {
				fputs("\\t", fp);
			} else if (c < 0x20) {
				fprintf(fp, "\\u%04x", c);
			} else {
				fputc(c, fp);
			}
		}
	}
	fputc('"', fp);
}

static void write_supervisor_status_json(const struct options *opt,
					 time_t started_at,
					 const struct auto_worker *workers,
					 const struct stream_group *groups,
					 int nr_groups,
					 const struct ss_native_cam_cfg *ncfgs,
					 unsigned int nr_ncfgs)
{
	char tmp[PATH_MAX];
	FILE *fp;
	unsigned int active = 0, i;
	int g;

	if (!opt->status_file || !opt->status_file[0])
		return;
	if (snprintf(tmp, sizeof(tmp), "%s.tmp.%d",
		     opt->status_file, (int)getpid()) >= (int)sizeof(tmp))
		return;

	for (i = 0; i < MAX_CAMERAS; i++) {
		if (workers[i].pid > 0)
			active++;
	}

	fp = fopen(tmp, "w");
	if (!fp)
		return;

	fprintf(fp, "{\n");
	fprintf(fp, "  \"version\": "); json_write_escaped(fp, SS_MPP_MOTIOND_VERSION); fprintf(fp, ",\n");
	fprintf(fp, "  \"pid\": %d,\n", (int)getpid());
	fprintf(fp, "  \"started_at\": %ld,\n", (long)started_at);
	fprintf(fp, "  \"updated_at\": %ld,\n", (long)time(NULL));
	fprintf(fp, "  \"enabled\": %s,\n", opt->enabled ? "true" : "false");
	fprintf(fp, "  \"detector\": ");
	json_write_escaped(fp, opt->detector_mode == DET_DIFF ? "diff" :
			   (opt->detector_mode == DET_RKNN ? "rknn" : "auto"));
	fprintf(fp, ",\n");
	fprintf(fp, "  \"rga_enabled\": %s,\n", opt->no_rga ? "false" : "true");
	fprintf(fp, "  \"prefilter\": %s,\n", opt->no_prefilter ? "false" : "true");
	fprintf(fp, "  \"use_native_cfg\": %s,\n", opt->use_native_cfg ? "true" : "false");
	fprintf(fp, "  \"diff_interval_ms\": %u,\n", opt->diff_interval_ms);
	fprintf(fp, "  \"npu_interval_ms\": %u,\n", opt->npu_interval_ms);
	fprintf(fp, "  \"cooldown\": %u,\n", opt->cooldown);
	fprintf(fp, "  \"event_seconds\": %u,\n", opt->event_seconds);
	fprintf(fp, "  \"classes\": ");
	json_write_escaped(fp, opt->classes_spec ? opt->classes_spec : DEFAULT_CLASSES);
	fprintf(fp, ",\n");
	fprintf(fp, "  \"force_cams\": ");
	json_write_escaped(fp, opt->force_cams_buf);
	fprintf(fp, ",\n");
	fprintf(fp, "  \"exclude_cams\": ");
	json_write_escaped(fp, opt->exclude_cams_buf);
	fprintf(fp, ",\n");
	fprintf(fp, "  \"model\": ");
	json_write_escaped(fp, opt->model_path ? opt->model_path : "");
	fprintf(fp, ",\n");
	fprintf(fp, "  \"active_workers\": %u,\n", active);
	fprintf(fp, "  \"cameras\": [\n");

	for (i = 0; i < nr_ncfgs; i++) {
		int widx = -1;
		bool has_shm = false;
		struct worker_stat wst;
		bool has_stat = false;

		for (g = 0; g < nr_groups; g++) {
			if (groups[g].cam_id == ncfgs[i].cam_id) {
				has_shm = true;
				break;
			}
		}
		for (g = 0; g < MAX_CAMERAS; g++) {
			if (workers[g].pid > 0 && workers[g].cam_id == ncfgs[i].cam_id) {
				widx = g;
				break;
			}
		}
		if (widx >= 0)
			has_stat = read_worker_stat(ncfgs[i].cam_id, &wst);

		fprintf(fp, "    {\n");
		fprintf(fp, "      \"cam_id\": %d,\n", ncfgs[i].cam_id);
		fprintf(fp, "      \"name\": "); json_write_escaped(fp, ncfgs[i].name); fprintf(fp, ",\n");
		fprintf(fp, "      \"cam_enabled\": %s,\n", ncfgs[i].enabled ? "true" : "false");
		fprintf(fp, "      \"video_type\": %d,\n", ncfgs[i].video_type);
		fprintf(fp, "      \"det_src\": %d,\n", ncfgs[i].det_src);
		fprintf(fp, "      \"policy\": ");
		json_write_escaped(fp, cam_policy_name(get_cam_policy(opt, ncfgs[i].cam_id)));
		fprintf(fp, ",\n");
		fprintf(fp, "      \"sensitivity\": %d,\n", ncfgs[i].sensitivity);
		fprintf(fp, "      \"threshold\": %d,\n", ncfgs[i].threshold);
		fprintf(fp, "      \"has_region\": %s,\n", ncfgs[i].has_region ? "true" : "false");
		fprintf(fp, "      \"has_shm\": %s,\n", has_shm ? "true" : "false");
		fprintf(fp, "      \"worker_running\": %s,\n", widx >= 0 ? "true" : "false");
		fprintf(fp, "      \"worker_pid\": %d,\n", widx >= 0 ? (int)workers[widx].pid : 0);
		fprintf(fp, "      \"codec\": "); json_write_escaped(fp, has_stat ? wst.codec : ""); fprintf(fp, ",\n");
		fprintf(fp, "      \"width\": %u,\n", has_stat ? wst.width : 0);
		fprintf(fp, "      \"height\": %u,\n", has_stat ? wst.height : 0);
		fprintf(fp, "      \"rga_active\": %s,\n", (has_stat && (wst.rga_diff || wst.rga_pre)) ? "true" : "false");
		fprintf(fp, "      \"zero_copy\": %s,\n", (has_stat && wst.zero_copy) ? "true" : "false");
		fprintf(fp, "      \"decoded_frames\": %" PRIu64 ",\n", has_stat ? wst.frames : (uint64_t)0);
		fprintf(fp, "      \"diff_checks\": %" PRIu64 ",\n", has_stat ? wst.diff_checks : (uint64_t)0);
		fprintf(fp, "      \"diff_rga\": %" PRIu64 ",\n", has_stat ? wst.diff_rga : (uint64_t)0);
		fprintf(fp, "      \"npu_inferences\": %" PRIu64 ",\n", has_stat ? wst.npu_inferences : (uint64_t)0);
		fprintf(fp, "      \"hits\": %" PRIu64 ",\n", has_stat ? wst.hits : (uint64_t)0);
		fprintf(fp, "      \"last_pre_ms\": %.2f,\n", has_stat ? wst.last_pre_ms : 0.0);
		fprintf(fp, "      \"last_infer_ms\": %.2f,\n", has_stat ? wst.last_infer_ms : 0.0);
		fprintf(fp, "      \"last_hit_time\": %ld,\n", has_stat ? wst.last_hit_time : 0L);
		fprintf(fp, "      \"eff_conf\": %.2f,\n", has_stat ? wst.conf :
			(double)ss_native_conf_from_sensitivity(ncfgs[i].sensitivity));
		fprintf(fp, "      \"eff_ratio\": %u,\n", has_stat ? wst.ratio :
			ss_native_ratio_from_threshold(ncfgs[i].threshold));
		fprintf(fp, "      \"last_hit_desc\": "); json_write_escaped(fp, has_stat ? wst.last_hit_desc : ""); fprintf(fp, "\n");
		fprintf(fp, "    }%s\n", (i + 1 < nr_ncfgs) ? "," : "");
	}

	fprintf(fp, "  ]\n}\n");
	fclose(fp);
	chmod(tmp, 0644);
	if (rename(tmp, opt->status_file) < 0)
		unlink(tmp);
}

static bool config_mtime_changed(const char *path, time_t *last_mtime,
				 long *last_nsec)
{
	struct stat st;

	if (!path || !*path)
		return false;
	if (stat(path, &st) != 0)
		return false;
	if (st.st_mtim.tv_sec != *last_mtime || st.st_mtim.tv_nsec != *last_nsec) {
		*last_mtime = st.st_mtim.tv_sec;
		*last_nsec = st.st_mtim.tv_nsec;
		return true;
	}
	return false;
}

static const char *redirect_status_file_to_tmpfs(const char *orig_path,
						 char *tmpfs_buf, size_t len)
{
	const char *rdir;
	char link_target[PATH_MAX];
	ssize_t rl;

	if (!orig_path || !*orig_path)
		return orig_path;
	if (!strncmp(orig_path, "/run/", 5) || !strncmp(orig_path, "/tmp/", 5))
		return orig_path;

	rdir = runtime_state_dir();
	if (!strncmp(rdir, "/var/", 5))
		return orig_path;
	if (snprintf(tmpfs_buf, len, "%s/ss_mpp_motiond.status.json", rdir) >=
	    (int)len)
		return orig_path;

	rl = readlink(orig_path, link_target, sizeof(link_target) - 1);
	if (rl > 0) {
		link_target[rl] = '\0';
		if (!strcmp(link_target, tmpfs_buf))
			return tmpfs_buf;
	}

	unlink(orig_path);
	if (symlink(tmpfs_buf, orig_path) == 0)
		return tmpfs_buf;
	return orig_path;
}

static int run_auto_supervisor(const struct options *base_opt)
{
	struct auto_worker workers[MAX_CAMERAS];
	struct options cur_opt = *base_opt;
	char status_tmpfs_path[PATH_MAX];
	const char *effective_status_file;
	unsigned long long end = 0;
	time_t started_at = time(NULL);
	time_t last_log_check = started_at;
	time_t cfg_mtime = 0;
	long cfg_nsec = 0;
	int i;

	effective_status_file = redirect_status_file_to_tmpfs(
		cur_opt.status_file, status_tmpfs_path, sizeof(status_tmpfs_path));
	cur_opt.status_file = effective_status_file;

	if (cur_opt.classes_buf[0])
		cur_opt.classes_spec = cur_opt.classes_buf;

	memset(workers, 0, sizeof(workers));
	for (i = 0; i < MAX_CAMERAS; i++)
		workers[i].cam_id = -1;

	if (cur_opt.config_path)
		config_mtime_changed(cur_opt.config_path, &cfg_mtime, &cfg_nsec);

	if (cur_opt.seconds)
		end = (unsigned long long)time(NULL) + cur_opt.seconds;

	printf("supervisor: started v%s (auto native mode, enabled=%u, model=%s, rga=%s, diff_ms=%u, npu_ms=%u, config=%s)\n",
	       SS_MPP_MOTIOND_VERSION,
	       cur_opt.enabled ? 1 : 0,
	       cur_opt.model_path ? cur_opt.model_path : "diff-only",
	       cur_opt.no_rga ? "off" : "auto",
	       cur_opt.diff_interval_ms, cur_opt.npu_interval_ms,
	       cur_opt.config_path ? cur_opt.config_path : "none");

	while (!stop_requested &&
	       (!end || (unsigned long long)time(NULL) < end)) {
		struct shm_seg segs[MAX_SEGMENTS];
		struct stream_group groups[MAX_GROUPS];
		struct ss_camera cams[MAX_CAMERAS];
		struct ss_native_cam_cfg ncfgs[MAX_CAMERAS];
		unsigned int nr_cams = 0, nr_ncfgs = 0;
		bool want_cam[MAX_CAMERAS];
		int n, nr_groups = 0;
		pid_t dead;

		/* Reap any exited children */
		while ((dead = waitpid(-1, NULL, WNOHANG)) > 0) {
			for (i = 0; i < MAX_CAMERAS; i++) {
				if (workers[i].pid == dead) {
					printf("supervisor: worker pid=%d (cam %d) exited\n",
					       (int)dead, workers[i].cam_id);
					workers[i].pid = 0;
					workers[i].cam_id = -1;
					break;
				}
			}
		}

		/* Hot-reload config on SIGHUP or config file mtime change */
		if (reload_requested ||
		    (cur_opt.config_path &&
		     config_mtime_changed(cur_opt.config_path, &cfg_mtime, &cfg_nsec))) {
			reload_requested = 0;
			if (cur_opt.config_path) {
				struct options next_opt = *base_opt;

				load_config_file(cur_opt.config_path, &next_opt);
				cur_opt = next_opt;
				cur_opt.status_file = effective_status_file;
				if (cur_opt.classes_buf[0])
					cur_opt.classes_spec = cur_opt.classes_buf;
				printf("supervisor: reloaded config %s (enabled=%u detector=%s rga=%s diff_ms=%u npu_ms=%u cooldown=%u classes=%s force_cams=%s exclude_cams=%s)\n",
				       cur_opt.config_path,
				       cur_opt.enabled ? 1 : 0,
				       cur_opt.detector_mode == DET_DIFF ? "diff" :
				       (cur_opt.detector_mode == DET_RKNN ? "rknn" : "auto"),
				       cur_opt.no_rga ? "off" : "auto",
				       cur_opt.diff_interval_ms,
				       cur_opt.npu_interval_ms,
				       cur_opt.cooldown,
				       cur_opt.classes_spec ? cur_opt.classes_spec : DEFAULT_CLASSES,
				       cur_opt.force_cams_buf[0] ? cur_opt.force_cams_buf : "-",
				       cur_opt.exclude_cams_buf[0] ? cur_opt.exclude_cams_buf : "-");
				/* Gracefully restart active workers to pick up new settings */
				for (i = 0; i < MAX_CAMERAS; i++) {
					if (workers[i].pid > 0)
						kill(workers[i].pid, SIGTERM);
				}
				for (i = 0; i < MAX_CAMERAS; i++) {
					if (workers[i].pid > 0) {
						waitpid(workers[i].pid, NULL, 0);
						workers[i].pid = 0;
						workers[i].cam_id = -1;
					}
				}
			}
		}

		n = read_segments(segs, MAX_SEGMENTS);
		if (n > 0)
			nr_groups = find_groups_ex(segs, n, groups, MAX_GROUPS, true);
		ss_camera_discover(cams, MAX_CAMERAS, &nr_cams);
		ss_native_load_all(cur_opt.system_db, ncfgs, MAX_CAMERAS, &nr_ncfgs);

		memset(want_cam, 0, sizeof(want_cam));
		for (i = 0; cur_opt.enabled && i < (int)nr_ncfgs; i++) {
			int g, cidx = -1, widx = -1, free_idx = -1;
			bool has_shm = false;
			enum cam_policy pol = get_cam_policy(&cur_opt, ncfgs[i].cam_id);
			const char *cam_dir = NULL;
			bool should_manage;

			if (!ncfgs[i].enabled)
				continue;
			if (pol == CAM_POLICY_EXCLUDE)
				continue;
			should_manage = (pol == CAM_POLICY_FORCE) ||
					(ncfgs[i].det_src == SS_DET_SRC_SURVEILLANCE);
			if (!should_manage)
				continue;

			for (g = 0; g < nr_groups; g++) {
				if (groups[g].cam_id == ncfgs[i].cam_id) {
					has_shm = true;
					break;
				}
			}
			if (!has_shm)
				continue;

			cidx = ss_camera_find(cams, nr_cams, ncfgs[i].cam_id,
					      ncfgs[i].name, -1);
			if (cidx >= 0) {
				cam_dir = cams[cidx].camera_dir;
			} else if (ncfgs[i].recording_path[0]) {
				struct stat dst;
				if (stat(ncfgs[i].recording_path, &dst) == 0 &&
				    S_ISDIR(dst.st_mode))
					cam_dir = ncfgs[i].recording_path;
			}
			if (!cam_dir)
				continue;

			for (g = 0; g < MAX_CAMERAS; g++) {
				if (workers[g].pid > 0 &&
				    workers[g].cam_id == ncfgs[i].cam_id) {
					widx = g;
					want_cam[g] = true;
					break;
				}
				if (workers[g].pid == 0 && free_idx < 0)
					free_idx = g;
			}

			if (widx < 0 && free_idx >= 0) {
				pid_t pid = fork();

				if (pid == 0) {
					char st_path[PATH_MAX];
					struct options child_opt = cur_opt;

					if (child_opt.classes_buf[0])
						child_opt.classes_spec = child_opt.classes_buf;
					child_opt.force_detect = (pol == CAM_POLICY_FORCE);
					signal(SIGHUP, SIG_IGN);
					child_opt.seconds = 0;
					snprintf(st_path, sizeof(st_path),
						 "%s/ss_mpp_motiond.cam%d.pending",
						 runtime_state_dir(),
						 ncfgs[i].cam_id);
					_exit(run_camera_worker(&child_opt,
								cam_dir,
								ncfgs[i].cam_id,
								-1, st_path) ? 1 : 0);
				} else if (pid > 0) {
					workers[free_idx].pid = pid;
					workers[free_idx].cam_id = ncfgs[i].cam_id;
					snprintf(workers[free_idx].camera_dir,
						 sizeof(workers[free_idx].camera_dir),
						 "%s", cam_dir);
					snprintf(workers[free_idx].camera_name,
						 sizeof(workers[free_idx].camera_name),
						 "%s", ncfgs[i].name);
					want_cam[free_idx] = true;
					printf("supervisor: spawned worker pid=%d cam_id=%d name=%s policy=%s dir=%s\n",
					       (int)pid, ncfgs[i].cam_id,
					       ncfgs[i].name, cam_policy_name(pol),
					       cam_dir);
				}
			}
		}

		/* Stop workers whose camera was disabled / switched off By SS / paused */
		for (i = 0; i < MAX_CAMERAS; i++) {
			if (workers[i].pid > 0 && !want_cam[i]) {
				printf("supervisor: stopping worker pid=%d cam_id=%d (%s)\n",
				       (int)workers[i].pid, workers[i].cam_id,
				       cur_opt.enabled ? "disabled or stream gone" : "paused by config");
				kill(workers[i].pid, SIGTERM);
			}
		}

		write_supervisor_status_json(&cur_opt, started_at, workers,
					     groups, nr_groups, ncfgs, nr_ncfgs);

		if (cur_opt.daemonize) {
			time_t now_chk = time(NULL);
			if (now_chk - last_log_check >= LOG_ROTATE_CHECK_SEC) {
				last_log_check = now_chk;
				rotate_active_log_if_large(
					cur_opt.logfile ? cur_opt.logfile : DEFAULT_LOGFILE);
			}
		}

		for (i = 0; i < 20 && !stop_requested && !reload_requested; i++) {
			if (end && (unsigned long long)time(NULL) >= end)
				break;
			usleep(200000);
			if ((i % 5) == 4) {
				if (cur_opt.config_path) {
					struct stat st;
					if (stat(cur_opt.config_path, &st) == 0 &&
					    (st.st_mtim.tv_sec != cfg_mtime ||
					     st.st_mtim.tv_nsec != cfg_nsec))
						break;
				}
				if (i < 19)
					write_supervisor_status_json(&cur_opt, started_at, workers,
								     groups, nr_groups, ncfgs, nr_ncfgs);
			}
		}
	}

	printf("supervisor: shutting down workers...\n");
	for (i = 0; i < MAX_CAMERAS; i++) {
		if (workers[i].pid > 0)
			kill(workers[i].pid, SIGTERM);
	}
	for (i = 0; i < MAX_CAMERAS; i++) {
		if (workers[i].pid > 0)
			waitpid(workers[i].pid, NULL, 0);
	}
	if (cur_opt.status_file && cur_opt.status_file[0])
		unlink(cur_opt.status_file);
	return 0;
}

static bool pidfile_already_running(const char *pidfile)
{
	FILE *fp;
	int pid = 0;
	char path[64];
	char cmd[256];
	int fd;
	ssize_t n, i;

	if (!pidfile || !*pidfile)
		return false;
	fp = fopen(pidfile, "r");
	if (!fp)
		return false;
	if (fscanf(fp, "%d", &pid) != 1 || pid <= 1 || pid == (int)getpid()) {
		fclose(fp);
		return false;
	}
	fclose(fp);

	if (kill((pid_t)pid, 0) != 0)
		return false;

	snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	n = read(fd, cmd, sizeof(cmd) - 1);
	close(fd);
	if (n <= 0)
		return false;
	for (i = 0; i < n; i++) {
		if (cmd[i] == '\0')
			cmd[i] = ' ';
	}
	cmd[n] = '\0';
	return strstr(cmd, "ss_mpp_motiond") != NULL;
}

static void ensure_parent_dir(const char *filepath)
{
	char dir[PATH_MAX];
	char *slash;

	if (!filepath || !*filepath)
		return;
	snprintf(dir, sizeof(dir), "%s", filepath);
	slash = strrchr(dir, '/');
	if (!slash || slash == dir)
		return;
	*slash = '\0';
	mkdir(dir, 0755);
}

static void rotate_log_if_large(const char *path)
{
	struct stat st;
	char old_path[PATH_MAX];

	if (!path || !*path)
		return;
	if (stat(path, &st) == 0 && (size_t)st.st_size >= LOG_ROTATE_BYTES) {
		if (snprintf(old_path, sizeof(old_path), "%s.old", path) <
		    (int)sizeof(old_path))
			rename(path, old_path);
	}
}

static int daemonize_process(const char *pidfile, const char *logfile)
{
	int pfd[2];
	pid_t pid;
	int fd;
	char ack = 0;
	const char *target_log = logfile ? logfile : DEFAULT_LOGFILE;

	if (pidfile_already_running(pidfile))
		_exit(0);

	if (pipe(pfd) < 0)
		return -errno;

	pid = fork();
	if (pid < 0) {
		int err = -errno;
		close(pfd[0]);
		close(pfd[1]);
		return err;
	}
	if (pid > 0) {
		ssize_t n;

		close(pfd[1]);
		/* Wait until grandchild has called setsid() and written pidfile */
		do {
			n = read(pfd[0], &ack, 1);
		} while (n < 0 && errno == EINTR);
		close(pfd[0]);
		_exit(n == 1 && ack == 1 ? 0 : 1);
	}

	close(pfd[0]);
	if (setsid() < 0) {
		close(pfd[1]);
		_exit(1);
	}

	pid = fork();
	if (pid < 0) {
		close(pfd[1]);
		_exit(1);
	}
	if (pid > 0) {
		close(pfd[1]);
		_exit(0);
	}

	fd = open("/dev/null", O_RDONLY);
	if (fd >= 0) {
		dup2(fd, STDIN_FILENO);
		if (fd > 2)
			close(fd);
	}

	ensure_parent_dir(target_log);
	rotate_log_if_large(target_log);
	fd = open(target_log, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
	if (fd < 0) {
		rotate_log_if_large("/var/tmp/ss_mpp_motiond.log");
		fd = open("/var/tmp/ss_mpp_motiond.log",
			  O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
	}
	if (fd >= 0) {
		dup2(fd, STDOUT_FILENO);
		dup2(fd, STDERR_FILENO);
		if (fd > 2)
			close(fd);
	}

	if (pidfile && *pidfile) {
		FILE *pf = fopen(pidfile, "w");

		if (pf) {
			fprintf(pf, "%d\n", (int)getpid());
			fclose(pf);
			chmod(pidfile, 0644);
		}
	}

	ack = 1;
	if (write(pfd[1], &ack, 1) < 0) {
		/* best effort */
	}
	close(pfd[1]);
	return 0;
}

static int parse_args(int argc, char **argv, struct options *opt)
{
	int i;

	memset(opt, 0, sizeof(*opt));
	opt->camera_group = -1;
	opt->camera_id = -1;
	opt->codec = CODEC_AUTO;
	opt->detector_mode = DET_AUTO;
	opt->enabled = true;
	opt->event_seconds = 10;
	opt->cooldown = 30;
	opt->write_lag = 40;
	opt->threshold = 16;
	opt->ratio_permille = 3;
	opt->diff_interval_ms = 200;
	opt->npu_interval_ms = 500;
	opt->conf_threshold = 0.45f;
	opt->nms_threshold = 0.45f;
	opt->use_native_cfg = true;
	opt->pidfile = DEFAULT_PIDFILE;
	opt->logfile = DEFAULT_LOGFILE;
	opt->bootstrap_cache = false;

	/* First pass: locate --config so explicit CLI flags override file defaults */
	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--config") && i + 1 < argc) {
			opt->config_path = argv[++i];
		}
	}
	if (opt->config_path)
		load_config_file(opt->config_path, opt);

	for (i = 1; i < argc; i++) {
		unsigned long long v;

		if (!strcmp(argv[i], "--auto")) {
			opt->auto_mode = true;
		} else if (!strcmp(argv[i], "--daemon")) {
			opt->daemonize = true;
		} else if (!strcmp(argv[i], "--config") && i + 1 < argc) {
			opt->config_path = argv[++i];
		} else if (!strcmp(argv[i], "--status-file") && i + 1 < argc) {
			opt->status_file = argv[++i];
		} else if (!strcmp(argv[i], "--pidfile") && i + 1 < argc) {
			opt->pidfile = argv[++i];
		} else if (!strcmp(argv[i], "--log-file") && i + 1 < argc) {
			opt->logfile = argv[++i];
		} else if (!strcmp(argv[i], "--system-db") && i + 1 < argc) {
			opt->system_db = argv[++i];
		} else if (!strcmp(argv[i], "--list-groups")) {
			opt->list_groups = true;
		} else if (!strcmp(argv[i], "--map") && i + 1 < argc) {
			opt->map_path = argv[++i];
		} else if (!strcmp(argv[i], "--state-file") && i + 1 < argc) {
			opt->state_file = argv[++i];
		} else if (!strcmp(argv[i], "--camera-group") && i + 1 < argc) {
			if (parse_u64(argv[++i], &v) || v > INT_MAX)
				return -EINVAL;
			opt->camera_group = (int)v;
		} else if (!strcmp(argv[i], "--camera-id") && i + 1 < argc) {
			if (parse_u64(argv[++i], &v) || v > INT_MAX)
				return -EINVAL;
			opt->camera_id = (int)v;
		} else if (!strcmp(argv[i], "--camera-name") && i + 1 < argc) {
			opt->camera_name = argv[++i];
		} else if (!strcmp(argv[i], "--camera-dir") && i + 1 < argc) {
			opt->camera_dir = argv[++i];
		} else if (!strcmp(argv[i], "--codec") && i + 1 < argc) {
			const char *c = argv[++i];
			if (!strcmp(c, "auto"))
				opt->codec = CODEC_AUTO;
			else if (!strcmp(c, "hevc") || !strcmp(c, "h265"))
				opt->codec = CODEC_HEVC;
			else if (!strcmp(c, "h264") || !strcmp(c, "avc"))
				opt->codec = CODEC_H264;
			else
				return -EINVAL;
		} else if (!strcmp(argv[i], "--detector") && i + 1 < argc) {
			const char *d = argv[++i];
			if (!strcmp(d, "auto"))
				opt->detector_mode = DET_AUTO;
			else if (!strcmp(d, "rknn") || !strcmp(d, "npu"))
				opt->detector_mode = DET_RKNN;
			else if (!strcmp(d, "diff"))
				opt->detector_mode = DET_DIFF;
			else
				return -EINVAL;
		} else if (!strcmp(argv[i], "--model") && i + 1 < argc) {
			opt->model_path = argv[++i];
		} else if (!strcmp(argv[i], "--rknn-lib") && i + 1 < argc) {
			opt->rknn_lib = argv[++i];
		} else if (!strcmp(argv[i], "--classes") && i + 1 < argc) {
			opt->classes_spec = argv[++i];
		} else if (!strcmp(argv[i], "--detection-db") && i + 1 < argc) {
			opt->detection_db = argv[++i];
		} else if (!strcmp(argv[i], "--conf") && i + 1 < argc) {
			if (parse_float_arg(argv[++i], &opt->conf_threshold))
				return -EINVAL;
			opt->conf_explicit = true;
		} else if (!strcmp(argv[i], "--nms") && i + 1 < argc) {
			if (parse_float_arg(argv[++i], &opt->nms_threshold))
				return -EINVAL;
		} else if (!strcmp(argv[i], "--diff-interval-ms") && i + 1 < argc) {
			if (parse_uint(argv[++i], &opt->diff_interval_ms))
				return -EINVAL;
		} else if (!strcmp(argv[i], "--npu-interval-ms") && i + 1 < argc) {
			if (parse_uint(argv[++i], &opt->npu_interval_ms))
				return -EINVAL;
		} else if (!strcmp(argv[i], "--no-prefilter")) {
			opt->no_prefilter = true;
		} else if (!strcmp(argv[i], "--no-rga")) {
			opt->no_rga = true;
		} else if (!strcmp(argv[i], "--no-native-cfg")) {
			opt->use_native_cfg = false;
		} else if (!strcmp(argv[i], "--force-cams") && i + 1 < argc) {
			snprintf(opt->force_cams_buf, sizeof(opt->force_cams_buf), "%s", argv[++i]);
		} else if (!strcmp(argv[i], "--exclude-cams") && i + 1 < argc) {
			snprintf(opt->exclude_cams_buf, sizeof(opt->exclude_cams_buf), "%s", argv[++i]);
		} else if (!strcmp(argv[i], "--force-detect")) {
			opt->force_detect = true;
		} else if (!strcmp(argv[i], "--reclog-only")) {
			opt->reclog_only = true;
		} else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) {
			if (parse_uint(argv[++i], &opt->seconds))
				return -EINVAL;
		} else if (!strcmp(argv[i], "--event-seconds") && i + 1 < argc) {
			if (parse_uint(argv[++i], &opt->event_seconds))
				return -EINVAL;
		} else if (!strcmp(argv[i], "--cooldown") && i + 1 < argc) {
			if (parse_uint(argv[++i], &opt->cooldown))
				return -EINVAL;
		} else if (!strcmp(argv[i], "--write-lag") && i + 1 < argc) {
			if (parse_uint(argv[++i], &opt->write_lag))
				return -EINVAL;
		} else if (!strcmp(argv[i], "--threshold") && i + 1 < argc) {
			if (parse_uint(argv[++i], &opt->threshold))
				return -EINVAL;
		} else if (!strcmp(argv[i], "--ratio-permille") && i + 1 < argc) {
			if (parse_uint(argv[++i], &opt->ratio_permille))
				return -EINVAL;
			opt->ratio_explicit = true;
		} else if (!strcmp(argv[i], "--dry-run")) {
			opt->dry_run = true;
		} else if (!strcmp(argv[i], "--verbose")) {
			opt->verbose = true;
		} else if (!strcmp(argv[i], "--bootstrap-cache")) {
			opt->bootstrap_cache = true;
		} else if (!strcmp(argv[i], "--wait-keyframe")) {
			opt->bootstrap_cache = false;
		} else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
			return -EINVAL;
		} else {
			return -EINVAL;
		}
	}

	if (opt->list_groups)
		return 0;

	/* Zero-arg default: enable --auto native mode */
	if (opt->camera_group < 0 && opt->camera_id < 0 &&
	    !opt->camera_name && !opt->camera_dir)
		opt->auto_mode = true;

	if (opt->state_file && !opt->state_file[0])
		return -EINVAL;
	if (opt->ratio_permille > 1000 || opt->threshold > 255)
		return -EINVAL;
	if (opt->conf_threshold <= 0.0f || opt->conf_threshold >= 1.0f ||
	    opt->nms_threshold <= 0.0f || opt->nms_threshold >= 1.0f)
		return -EINVAL;
	if (!opt->event_seconds)
		opt->event_seconds = 1;

	return 0;
}

int main(int argc, char **argv)
{
	struct options opt;
	char default_model[PATH_MAX];
	char camera_dir[SS_CAMERA_PATH_LEN];
	char default_state_path[PATH_MAX];
	const char *state_path;
	int stream_group = -1;
	int camera_id = -1;
	int n, ret;

	setvbuf(stdout, NULL, _IOLBF, 0);
	ret = parse_args(argc, argv, &opt);
	if (ret) {
		usage(argv[0]);
		return 2;
	}

	if (opt.list_groups)
		return cmd_list_groups(opt.system_db);

	if (!opt.model_path && opt.detector_mode != DET_DIFF)
		opt.model_path = resolve_default_model(default_model,
						       sizeof(default_model));
	if (opt.detector_mode == DET_RKNN && !opt.model_path) {
		fprintf(stderr, "--detector rknn requires --model FILE\n");
		return 2;
	}

	if (opt.daemonize) {
		ret = daemonize_process(opt.pidfile, opt.logfile);
		if (ret) {
			fprintf(stderr, "failed to daemonize: %d\n", ret);
			return 1;
		}
		setvbuf(stdout, NULL, _IOLBF, 0);
	}

	signal(SIGINT, handle_signal);
	signal(SIGTERM, handle_signal);
	signal(SIGHUP, handle_reload_signal);

	if (opt.auto_mode) {
		ret = run_auto_supervisor(&opt);
		if (opt.daemonize && opt.pidfile)
			unlink(opt.pidfile);
		return ret ? 1 : 0;
	}

	ret = resolve_camera(&opt, camera_dir, sizeof(camera_dir),
			     &stream_group, &camera_id);
	if (ret) {
		fprintf(stderr, "failed to resolve camera dir/group: %d\n", ret);
		return 1;
	}
	if (opt.state_file) {
		state_path = opt.state_file;
	} else {
		n = snprintf(default_state_path, sizeof(default_state_path),
			     "%s/ss_mpp_motiond.%08" PRIx32 ".pending",
			     runtime_state_dir(),
			     camera_path_hash(camera_dir));
		if (n < 0 || (size_t)n >= sizeof(default_state_path)) {
			fprintf(stderr, "pending state path is too long\n");
			return 1;
		}
		state_path = default_state_path;
	}

	printf("camera_dir=%s camera_id=%d group=%d detector=%s codec=%s reclog_only=%u state=%s dry_run=%u\n",
	       camera_dir, camera_id, stream_group,
	       (opt.detector_mode == DET_RKNN || (opt.detector_mode == DET_AUTO && opt.model_path)) ? "rknn" : "diff",
	       codec_name(opt.codec), opt.reclog_only ? 1 : 0,
	       state_path, opt.dry_run ? 1 : 0);
	ret = run_camera_worker(&opt, camera_dir, camera_id, stream_group,
				state_path);
	if (opt.daemonize && opt.pidfile)
		unlink(opt.pidfile);
	return ret ? 1 : 0;
}
