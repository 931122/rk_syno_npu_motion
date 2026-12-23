#define _GNU_SOURCE

#include "ss_native_cfg.h"

#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct sqlite3 sqlite3;
typedef struct sqlite3_stmt sqlite3_stmt;

#define SQLITE_OK 0
#define SQLITE_ROW 100
#define SQLITE_OPEN_READONLY 0x00000001

typedef int (*fn_open_v2)(const char *, sqlite3 **, int, const char *);
typedef int (*fn_close)(sqlite3 *);
typedef int (*fn_busy_timeout)(sqlite3 *, int);
typedef int (*fn_prepare_v2)(sqlite3 *, const char *, int, sqlite3_stmt **, const char **);
typedef int (*fn_bind_int)(sqlite3_stmt *, int, int);
typedef int (*fn_step)(sqlite3_stmt *);
typedef int (*fn_finalize)(sqlite3_stmt *);
typedef int (*fn_column_int)(sqlite3_stmt *, int);
typedef const unsigned char *(*fn_column_text)(sqlite3_stmt *, int);

struct native_sql_api {
	void *dl;
	fn_open_v2 open_v2;
	fn_close close;
	fn_busy_timeout busy_timeout;
	fn_prepare_v2 prepare_v2;
	fn_bind_int bind_int;
	fn_step step;
	fn_finalize finalize;
	fn_column_int column_int;
	fn_column_text column_text;
};

static struct native_sql_api g_nsql;

static int load_nsql(void)
{
	const char *libs[] = {
		"/usr/lib/libsqlite3.so.0",
		"libsqlite3.so.0",
		"libsqlite3.so",
	};
	size_t i;

	if (g_nsql.dl)
		return 0;

	for (i = 0; i < sizeof(libs) / sizeof(libs[0]); i++) {
		g_nsql.dl = dlopen(libs[i], RTLD_NOW | RTLD_LOCAL);
		if (g_nsql.dl)
			break;
	}
	if (!g_nsql.dl)
		return -ENOENT;

#define LOAD_SYM(field, sym) do { \
	g_nsql.field = (fn_##field)dlsym(g_nsql.dl, #sym); \
	if (!g_nsql.field) { \
		dlclose(g_nsql.dl); \
		g_nsql.dl = NULL; \
		return -ENOSYS; \
	} \
} while (0)

	LOAD_SYM(open_v2, sqlite3_open_v2);
	LOAD_SYM(close, sqlite3_close);
	LOAD_SYM(busy_timeout, sqlite3_busy_timeout);
	LOAD_SYM(prepare_v2, sqlite3_prepare_v2);
	LOAD_SYM(bind_int, sqlite3_bind_int);
	LOAD_SYM(step, sqlite3_step);
	LOAD_SYM(finalize, sqlite3_finalize);
	LOAD_SYM(column_int, sqlite3_column_int);
	LOAD_SYM(column_text, sqlite3_column_text);
#undef LOAD_SYM

	return 0;
}

static const char *resolve_system_db(const char *override_path, char *buf, size_t len)
{
	struct stat st;
	const char *candidates[] = {
		"/var/packages/SurveillanceStation/target/system.db",
		"/volume1/@appstore/SurveillanceStation/system.db",
		"/volume2/@appstore/SurveillanceStation/system.db",
	};
	size_t i;

	if (override_path && *override_path)
		return override_path;

	for (i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
		if (stat(candidates[i], &st) == 0) {
			snprintf(buf, len, "%s", candidates[i]);
			return buf;
		}
	}
	return NULL;
}

static int hex_nibble(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return 10 + (c - 'a');
	if (c >= 'A' && c <= 'F')
		return 10 + (c - 'A');
	return -1;
}

static void parse_region_hex(const char *hex, struct ss_native_cam_cfg *cfg)
{
	size_t i, active = 0;

	memset(cfg->region, 1, sizeof(cfg->region));
	cfg->has_region = false;
	if (!hex)
		return;

	if (strlen(hex) < SS_REGION_CELLS / 4)
		return;

	memset(cfg->region, 0, sizeof(cfg->region));
	for (i = 0; i < SS_REGION_CELLS / 4; i++) {
		int v = hex_nibble(hex[i]);
		int bit;

		if (v < 0) {
			memset(cfg->region, 1, sizeof(cfg->region));
			cfg->has_region = false;
			return;
		}
		for (bit = 0; bit < 4; bit++) {
			uint8_t on = (uint8_t)((v >> (3 - bit)) & 1);
			cfg->region[i * 4 + (size_t)bit] = on;
			if (on)
				active++;
		}
	}

	if (active > 0 && active < SS_REGION_CELLS)
		cfg->has_region = true;
	else if (active == 0)
		memset(cfg->region, 1, sizeof(cfg->region));
}

static void fill_cam_row(sqlite3_stmt *stmt, struct ss_native_cam_cfg *cfg)
{
	const unsigned char *name;
	const unsigned char *reg;
	const unsigned char *rec_path;

	memset(cfg, 0, sizeof(*cfg));
	cfg->cam_id = g_nsql.column_int(stmt, 0);
	cfg->enabled = g_nsql.column_int(stmt, 1);
	name = g_nsql.column_text(stmt, 2);
	snprintf(cfg->name, sizeof(cfg->name), "%s", name ? (const char *)name : "");
	cfg->det_src = g_nsql.column_int(stmt, 3);
	cfg->sensitivity = g_nsql.column_int(stmt, 4);
	cfg->threshold = g_nsql.column_int(stmt, 5);
	cfg->short_live_sec = g_nsql.column_int(stmt, 6);
	reg = g_nsql.column_text(stmt, 7);
	parse_region_hex(reg ? (const char *)reg : NULL, cfg);
	rec_path = g_nsql.column_text(stmt, 8);
	snprintf(cfg->recording_path, sizeof(cfg->recording_path), "%s",
		 rec_path ? (const char *)rec_path : "");
	cfg->video_type = g_nsql.column_int(stmt, 9);

	if (cfg->sensitivity <= 0 || cfg->sensitivity > 99)
		cfg->sensitivity = 70;
	if (cfg->threshold <= 0 || cfg->threshold > 99)
		cfg->threshold = 10;
}

int ss_native_load_all(const char *system_db,
		       struct ss_native_cam_cfg *out,
		       unsigned int max_cams,
		       unsigned int *nr_out)
{
	char db_buf[512];
	const char *db_path;
	sqlite3 *db = NULL;
	sqlite3_stmt *stmt = NULL;
	unsigned int nr = 0;
	int rc, ret;

	if (!out || !nr_out)
		return -EINVAL;
	*nr_out = 0;

	ret = load_nsql();
	if (ret)
		return ret;

	db_path = resolve_system_db(system_db, db_buf, sizeof(db_buf));
	if (!db_path)
		return -ENOENT;

	rc = g_nsql.open_v2(db_path, &db, SQLITE_OPEN_READONLY, NULL);
	if (rc != SQLITE_OK) {
		if (db)
			g_nsql.close(db);
		return -EIO;
	}
	g_nsql.busy_timeout(db, 3000);

	rc = g_nsql.prepare_v2(db,
		"SELECT c.id, COALESCE(c.enabled, 1), COALESCE(c.name, ''), "
		"       COALESCE(d.det_src, -1), COALESCE(d.sensitivity, 70), "
		"       COALESCE(d.threshold, 10), COALESCE(d.shortlivesecond, 0), "
		"       d.region, COALESCE(c.recording_path, ''), "
		"       COALESCE(c.video_type, 0) "
		"FROM camera c "
		"LEFT JOIN camdetsetting d "
		"  ON d.cam_id = c.id AND d.type = 1 AND COALESCE(d.owner_ds_id, 0) = 0 "
		"ORDER BY c.id ASC;",
		-1, &stmt, NULL);
	if (rc != SQLITE_OK) {
		g_nsql.close(db);
		return -EIO;
	}

	while (nr < max_cams && g_nsql.step(stmt) == SQLITE_ROW) {
		fill_cam_row(stmt, &out[nr]);
		nr++;
	}

	g_nsql.finalize(stmt);
	g_nsql.close(db);
	*nr_out = nr;
	return 0;
}

int ss_native_load_camera(const char *system_db,
			  int cam_id,
			  struct ss_native_cam_cfg *out)
{
	char db_buf[512];
	const char *db_path;
	sqlite3 *db = NULL;
	sqlite3_stmt *stmt = NULL;
	int rc, ret;

	if (!out || cam_id < 0)
		return -EINVAL;

	ret = load_nsql();
	if (ret)
		return ret;

	db_path = resolve_system_db(system_db, db_buf, sizeof(db_buf));
	if (!db_path)
		return -ENOENT;

	rc = g_nsql.open_v2(db_path, &db, SQLITE_OPEN_READONLY, NULL);
	if (rc != SQLITE_OK) {
		if (db)
			g_nsql.close(db);
		return -EIO;
	}
	g_nsql.busy_timeout(db, 3000);

	rc = g_nsql.prepare_v2(db,
		"SELECT c.id, COALESCE(c.enabled, 1), COALESCE(c.name, ''), "
		"       COALESCE(d.det_src, -1), COALESCE(d.sensitivity, 70), "
		"       COALESCE(d.threshold, 10), COALESCE(d.shortlivesecond, 0), "
		"       d.region, COALESCE(c.recording_path, ''), "
		"       COALESCE(c.video_type, 0) "
		"FROM camera c "
		"LEFT JOIN camdetsetting d "
		"  ON d.cam_id = c.id AND d.type = 1 AND COALESCE(d.owner_ds_id, 0) = 0 "
		"WHERE c.id = ? LIMIT 1;",
		-1, &stmt, NULL);
	if (rc != SQLITE_OK) {
		g_nsql.close(db);
		return -EIO;
	}

	g_nsql.bind_int(stmt, 1, cam_id);
	ret = -ENOENT;
	if (g_nsql.step(stmt) == SQLITE_ROW) {
		fill_cam_row(stmt, out);
		ret = 0;
	}

	g_nsql.finalize(stmt);
	g_nsql.close(db);
	return ret;
}

int ss_native_cam_id_from_cpid(int cpid)
{
	char path[64];
	char buf[512];
	int fd;
	ssize_t n, i;
	bool is_sscamerad = false;
	bool expect_id = false;

	if (cpid <= 0)
		return -1;

	snprintf(path, sizeof(path), "/proc/%d/cmdline", cpid);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;

	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = '\0';

	i = 0;
	while (i < n) {
		const char *arg = buf + i;
		size_t alen = strlen(arg);

		if (strstr(arg, "sscamerad"))
			is_sscamerad = true;
		else if (expect_id) {
			char *end = NULL;
			long v = strtol(arg, &end, 10);

			if (end != arg && !*end && v > 0)
				return (int)v;
			expect_id = false;
		} else if (!strcmp(arg, "-c")) {
			expect_id = true;
		} else if (!strncmp(arg, "-c", 2) && isdigit((unsigned char)arg[2])) {
			return atoi(arg + 2);
		}
		i += (ssize_t)alen + 1;
	}

	return is_sscamerad ? -1 : -1;
}

bool ss_native_region_hit_xy(const struct ss_native_cam_cfg *cfg,
			     unsigned int x, unsigned int y,
			     unsigned int width, unsigned int height)
{
	unsigned int gx, gy;

	if (!cfg || !cfg->has_region || !width || !height)
		return true;

	gx = (unsigned int)(((uint64_t)x * SS_REGION_W) / width);
	gy = (unsigned int)(((uint64_t)y * SS_REGION_H) / height);
	if (gx >= SS_REGION_W)
		gx = SS_REGION_W - 1;
	if (gy >= SS_REGION_H)
		gy = SS_REGION_H - 1;
	return cfg->region[gy * SS_REGION_W + gx] != 0;
}

bool ss_native_region_hit_box(const struct ss_native_cam_cfg *cfg,
			      int x1, int y1, int x2, int y2,
			      unsigned int width, unsigned int height)
{
	int cx, cy;

	if (!cfg || !cfg->has_region || !width || !height)
		return true;
	if (x2 < x1) {
		int t = x1;
		x1 = x2;
		x2 = t;
	}
	if (y2 < y1) {
		int t = y1;
		y1 = y2;
		y2 = t;
	}

	cx = (x1 + x2) / 2;
	cy = (y1 + y2) / 2;
	if (cx < 0)
		cx = 0;
	if (cy < 0)
		cy = 0;
	if (ss_native_region_hit_xy(cfg, (unsigned int)cx, (unsigned int)cy,
				    width, height))
		return true;

	/* Also check lower-center (feet/ground contact point for people/cars) */
	cy = y1 + ((y2 - y1) * 3) / 4;
	if (cy < 0)
		cy = 0;
	return ss_native_region_hit_xy(cfg, (unsigned int)cx, (unsigned int)cy,
				       width, height);
}

float ss_native_conf_from_sensitivity(int sensitivity)
{
	float conf;

	if (sensitivity < 1)
		sensitivity = 1;
	if (sensitivity > 99)
		sensitivity = 99;
	/* sensitivity 90 -> 0.35, 70 -> 0.45, 50 -> 0.55, 10 -> 0.75 */
	conf = 0.80f - 0.005f * (float)sensitivity;
	if (conf < 0.25f)
		conf = 0.25f;
	if (conf > 0.85f)
		conf = 0.85f;
	return conf;
}

unsigned int ss_native_ratio_from_threshold(int threshold)
{
	unsigned int r;

	if (threshold < 1)
		threshold = 1;
	if (threshold > 99)
		threshold = 99;
	/* threshold 10 -> 3 permille, 50 -> 15 permille, 90 -> 27 permille */
	r = (unsigned int)((threshold * 3) / 10);
	return r < 2 ? 2 : r;
}
