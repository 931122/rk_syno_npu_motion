#define _GNU_SOURCE

#include "ss_event_db.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBIW_ASSERT(x) ((void)(x))
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#include "third_party/stb_image_write.h"
#pragma GCC diagnostic pop

#define MOTION_BUCKET_SECONDS 1800

/* Minimal sqlite3 ABI definitions loaded dynamically from libsqlite3.so.0 */
typedef struct sqlite3 sqlite3;
typedef struct sqlite3_stmt sqlite3_stmt;

#define SQLITE_OK 0
#define SQLITE_ROW 100
#define SQLITE_DONE 101
#define SQLITE_OPEN_READWRITE 0x00000002
#define SQLITE_TRANSIENT ((void (*)(void *))-1)

typedef int (*fn_sqlite3_open_v2)(const char *, sqlite3 **, int, const char *);
typedef int (*fn_sqlite3_close)(sqlite3 *);
typedef int (*fn_sqlite3_busy_timeout)(sqlite3 *, int);
typedef int (*fn_sqlite3_exec)(sqlite3 *, const char *, int (*)(void *, int, char **, char **), void *, char **);
typedef void (*fn_sqlite3_free)(void *);
typedef int (*fn_sqlite3_prepare_v2)(sqlite3 *, const char *, int, sqlite3_stmt **, const char **);
typedef int (*fn_sqlite3_bind_int)(sqlite3_stmt *, int, int);
typedef int (*fn_sqlite3_bind_int64)(sqlite3_stmt *, int, int64_t);
typedef int (*fn_sqlite3_bind_text)(sqlite3_stmt *, int, const char *, int, void (*)(void *));
typedef int (*fn_sqlite3_bind_null)(sqlite3_stmt *, int);
typedef int (*fn_sqlite3_step)(sqlite3_stmt *);
typedef int (*fn_sqlite3_finalize)(sqlite3_stmt *);
typedef const char *(*fn_sqlite3_errmsg)(sqlite3 *);

struct sqlite_api {
	void *dl;
	fn_sqlite3_open_v2 open_v2;
	fn_sqlite3_close close;
	fn_sqlite3_busy_timeout busy_timeout;
	fn_sqlite3_exec exec;
	fn_sqlite3_free free_fn;
	fn_sqlite3_prepare_v2 prepare_v2;
	fn_sqlite3_bind_int bind_int;
	fn_sqlite3_bind_int64 bind_int64;
	fn_sqlite3_bind_text bind_text;
	fn_sqlite3_bind_null bind_null;
	fn_sqlite3_step step;
	fn_sqlite3_finalize finalize;
	fn_sqlite3_errmsg errmsg;
};

static struct sqlite_api g_sql;

static int load_sqlite_api(void)
{
	const char *libs[] = {
		"/usr/lib/libsqlite3.so.0",
		"libsqlite3.so.0",
		"libsqlite3.so",
	};
	size_t i;

	if (g_sql.dl)
		return 0;

	for (i = 0; i < sizeof(libs) / sizeof(libs[0]); i++) {
		g_sql.dl = dlopen(libs[i], RTLD_NOW | RTLD_LOCAL);
		if (g_sql.dl)
			break;
	}
	if (!g_sql.dl) {
		fprintf(stderr, "event_db: failed to load libsqlite3: %s\n",
			dlerror());
		return -ENOENT;
	}

#define LOAD_SQL(field, sym) do { \
	g_sql.field = (fn_##sym)dlsym(g_sql.dl, #sym); \
	if (!g_sql.field) { \
		fprintf(stderr, "event_db: missing symbol %s\n", #sym); \
		dlclose(g_sql.dl); \
		g_sql.dl = NULL; \
		return -ENOSYS; \
	} \
} while (0)

	LOAD_SQL(open_v2, sqlite3_open_v2);
	LOAD_SQL(close, sqlite3_close);
	LOAD_SQL(busy_timeout, sqlite3_busy_timeout);
	LOAD_SQL(exec, sqlite3_exec);
	LOAD_SQL(free_fn, sqlite3_free);
	LOAD_SQL(prepare_v2, sqlite3_prepare_v2);
	LOAD_SQL(bind_int, sqlite3_bind_int);
	LOAD_SQL(bind_int64, sqlite3_bind_int64);
	LOAD_SQL(bind_text, sqlite3_bind_text);
	LOAD_SQL(bind_null, sqlite3_bind_null);
	LOAD_SQL(step, sqlite3_step);
	LOAD_SQL(finalize, sqlite3_finalize);
	LOAD_SQL(errmsg, sqlite3_errmsg);
#undef LOAD_SQL

	return 0;
}

static uint8_t clamp_u8(int v)
{
	if (v < 0)
		return 0;
	if (v > 255)
		return 255;
	return (uint8_t)v;
}

static void jpeg_write_cb(void *ctx, void *data, int size)
{
	struct ss_jpeg_buf *buf = ctx;
	size_t need;

	if (size <= 0)
		return;
	need = buf->len + (size_t)size;
	if (need > buf->cap) {
		size_t ncap = buf->cap ? buf->cap * 2 : 16384;
		uint8_t *p;

		while (ncap < need)
			ncap *= 2;
		p = realloc(buf->data, ncap);
		if (!p)
			return;
		buf->data = p;
		buf->cap = ncap;
	}
	memcpy(buf->data + buf->len, data, (size_t)size);
	buf->len += (size_t)size;
}

int ss_jpeg_encode_rgb(const uint8_t *rgb,
		       unsigned int width, unsigned int height,
		       int quality, struct ss_jpeg_buf *out)
{
	int ok;

	if (!rgb || !width || !height || !out)
		return -EINVAL;

	memset(out, 0, sizeof(*out));
	ok = stbi_write_jpg_to_func(jpeg_write_cb, out, (int)width, (int)height,
				    3, rgb, quality > 0 ? quality : 75);
	if (!ok || !out->data || !out->len) {
		ss_jpeg_free(out);
		return -EIO;
	}
	return 0;
}

int ss_jpeg_encode_nv12(const uint8_t *nv12,
			unsigned int src_w, unsigned int src_h,
			unsigned int hstride, unsigned int vstride,
			unsigned int dst_w, unsigned int dst_h,
			int quality, struct ss_jpeg_buf *out)
{
	const uint8_t *y_plane = nv12;
	const uint8_t *uv_plane = nv12 + (size_t)hstride * vstride;
	uint8_t *rgb;
	unsigned int dy, dx;
	int ok;

	if (!nv12 || !src_w || !src_h || !dst_w || !dst_h || !out)
		return -EINVAL;

	memset(out, 0, sizeof(*out));
	rgb = malloc((size_t)dst_w * dst_h * 3);
	if (!rgb)
		return -ENOMEM;

	for (dy = 0; dy < dst_h; dy++) {
		unsigned int sy = (unsigned int)(((uint64_t)dy * src_h) / dst_h);
		const uint8_t *y_row;
		const uint8_t *uv_row;
		uint8_t *dst_row;

		if (sy >= src_h)
			sy = src_h - 1;
		y_row = y_plane + (size_t)sy * hstride;
		uv_row = uv_plane + (size_t)(sy >> 1) * hstride;
		dst_row = rgb + (size_t)dy * dst_w * 3;

		for (dx = 0; dx < dst_w; dx++) {
			unsigned int sx = (unsigned int)(((uint64_t)dx * src_w) / dst_w);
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

	ok = stbi_write_jpg_to_func(jpeg_write_cb, out, (int)dst_w, (int)dst_h,
				    3, rgb, quality > 0 ? quality : 75);
	free(rgb);
	if (!ok || !out->data || !out->len) {
		ss_jpeg_free(out);
		return -EIO;
	}
	return 0;
}

void ss_jpeg_free(struct ss_jpeg_buf *buf)
{
	if (!buf)
		return;
	free(buf->data);
	buf->data = NULL;
	buf->len = 0;
	buf->cap = 0;
}

static int ensure_dir_mode(const char *path, mode_t mode)
{
	struct stat st;

	if (stat(path, &st) == 0) {
		if (!S_ISDIR(st.st_mode))
			return -ENOTDIR;
		return 0;
	}
	if (mkdir(path, mode) < 0 && errno != EEXIST)
		return -errno;
	chmod(path, mode);
	return 0;
}

static int derive_recording_share(const char *camera_dir, char *share, size_t len)
{
	const char *slash;
	size_t n;

	if (!camera_dir || !*camera_dir)
		return -EINVAL;
	n = strlen(camera_dir);
	while (n > 1 && camera_dir[n - 1] == '/')
		n--;
	slash = memrchr(camera_dir, '/', n);
	if (!slash || slash == camera_dir)
		return -EINVAL;
	n = (size_t)(slash - camera_dir);
	if (n >= len)
		return -ENAMETOOLONG;
	memcpy(share, camera_dir, n);
	share[n] = '\0';
	return 0;
}

static int append_thumb_container(const char *camera_dir, int camera_id,
				  time_t start, const struct ss_jpeg_buf *thumb,
				  char *token_out, size_t token_len)
{
	char share[PATH_MAX];
	char dir1[PATH_MAX];
	char dir2[PATH_MAX];
	char file[PATH_MAX];
	int64_t bucket;
	off_t off;
	ssize_t written;
	int fd, ret;

	if (!thumb || !thumb->data || !thumb->len)
		return 0;

	ret = derive_recording_share(camera_dir, share, sizeof(share));
	if (ret)
		return ret;

	if (snprintf(dir1, sizeof(dir1), "%s/@DetectionEvent", share) >= (int)sizeof(dir1) ||
	    snprintf(dir2, sizeof(dir2), "%s/@DetectionEvent/Motion", share) >= (int)sizeof(dir2))
		return -ENAMETOOLONG;

	ret = ensure_dir_mode(dir1, 0755);
	if (ret)
		return ret;
	ret = ensure_dir_mode(dir2, 0755);
	if (ret)
		return ret;

	bucket = ((int64_t)start / MOTION_BUCKET_SECONDS) * MOTION_BUCKET_SECONDS;
	if (snprintf(file, sizeof(file), "%s/%d-%" PRId64, dir2, camera_id, bucket) >= (int)sizeof(file))
		return -ENAMETOOLONG;

	fd = open(file, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
	if (fd < 0)
		return -errno;

	off = lseek(fd, 0, SEEK_END);
	if (off < 0) {
		ret = -errno;
		close(fd);
		return ret;
	}

	written = write(fd, thumb->data, thumb->len);
	if (written != (ssize_t)thumb->len) {
		ret = written < 0 ? -errno : -EIO;
		close(fd);
		return ret;
	}
	{
		struct stat dst;

		if (stat(share, &dst) == 0) {
			if (fchown(fd, dst.st_uid, dst.st_gid) < 0) {
				/* best effort */
			}
		}
	}
	fsync(fd);
	close(fd);
	chmod(file, 0644);

	snprintf(token_out, token_len, "%" PRId64 ",%zu", (int64_t)off, thumb->len);
	return 0;
}

static int derive_sibling_db(const char *db_path, const char *filename,
			     char *out, size_t len)
{
	const char *slash;
	size_t dir_len;

	if (!db_path || !*db_path)
		return -EINVAL;
	slash = strrchr(db_path, '/');
	if (!slash)
		return -EINVAL;
	dir_len = (size_t)(slash - db_path);
	if (dir_len + 1 + strlen(filename) >= len)
		return -ENAMETOOLONG;
	memcpy(out, db_path, dir_len);
	out[dir_len] = '/';
	strcpy(out + dir_len + 1, filename);
	return 0;
}

/*
 * Surveillance Station 9.3+ Event Center reads event_center.db
 * (table event_center_event, event_type=10 for Motion Detection,
 * thumbnail_dir=0 for @DetectionEvent/Motion).
 */
static int insert_event_center_motion(const char *detection_db,
				      int camera_id,
				      time_t start, time_t stop,
				      const char *description,
				      const char *token)
{
	char ec_path[PATH_MAX];
	struct stat st;
	sqlite3 *db = NULL;
	sqlite3_stmt *stmt = NULL;
	int64_t duration = (int64_t)(stop - start);
	bool exists = false;
	int rc, ret = 0;

	if (derive_sibling_db(detection_db, "event_center.db",
			      ec_path, sizeof(ec_path)))
		return 0;
	if (stat(ec_path, &st) != 0)
		return 0;

	rc = g_sql.open_v2(ec_path, &db, SQLITE_OPEN_READWRITE, NULL);
	if (rc != SQLITE_OK) {
		if (db)
			g_sql.close(db);
		return -EIO;
	}
	g_sql.busy_timeout(db, 5000);

	rc = g_sql.exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL);
	if (rc != SQLITE_OK) {
		ret = -EBUSY;
		goto out_close;
	}

	rc = g_sql.prepare_v2(db,
		"SELECT 1 FROM event_center_event "
		"WHERE camera_id = ? AND start_time = ? AND event_type = 10 LIMIT 1;",
		-1, &stmt, NULL);
	if (rc == SQLITE_OK) {
		g_sql.bind_int(stmt, 1, camera_id);
		g_sql.bind_int64(stmt, 2, (int64_t)start);
		if (g_sql.step(stmt) == SQLITE_ROW)
			exists = true;
		g_sql.finalize(stmt);
		stmt = NULL;
	}

	if (!exists) {
		rc = g_sql.prepare_v2(db,
			"INSERT INTO event_center_event "
			"(camera_id, task_id, task_result_id, start_time, duration, "
			" object_type, event_type, detail, thumbnail_url, thumbnail_dir) "
			"VALUES (?, 0, 0, ?, ?, 0, 10, ?, ?, 0);",
			-1, &stmt, NULL);
		if (rc != SQLITE_OK) {
			fprintf(stderr, "event_center: prepare insert failed: %s\n",
				g_sql.errmsg(db));
			ret = -EIO;
			goto out_rollback;
		}
		g_sql.bind_int(stmt, 1, camera_id);
		g_sql.bind_int64(stmt, 2, (int64_t)start);
		g_sql.bind_int64(stmt, 3, duration > 0 ? duration : 1);
		if (description && *description)
			g_sql.bind_text(stmt, 4, description, -1, SQLITE_TRANSIENT);
		else
			g_sql.bind_text(stmt, 4, "ss_mpp_motiond", -1, SQLITE_TRANSIENT);
		if (token && *token)
			g_sql.bind_text(stmt, 5, token, -1, SQLITE_TRANSIENT);
		else
			g_sql.bind_text(stmt, 5, "", -1, SQLITE_TRANSIENT);

		rc = g_sql.step(stmt);
		g_sql.finalize(stmt);
		stmt = NULL;
		if (rc != SQLITE_DONE) {
			fprintf(stderr, "event_center: insert failed: %s\n",
				g_sql.errmsg(db));
			ret = -EIO;
			goto out_rollback;
		}
	}

	rc = g_sql.exec(db, "COMMIT;", NULL, NULL, NULL);
	if (rc != SQLITE_OK) {
		ret = -EIO;
		goto out_rollback;
	}
	goto out_close;

out_rollback:
	if (stmt)
		g_sql.finalize(stmt);
	g_sql.exec(db, "ROLLBACK;", NULL, NULL, NULL);
out_close:
	g_sql.close(db);
	return ret;
}

int ss_event_db_insert_motion(const char *detection_db,
			      const char *camera_dir,
			      int camera_id,
			      time_t start, time_t stop,
			      const char *description,
			      const struct ss_jpeg_buf *thumb,
			      bool dry_run,
			      char *thumb_token_out,
			      size_t thumb_token_len)
{
	const char *db_path = (detection_db && *detection_db) ? detection_db : SS_EVENT_DEFAULT_DB;
	sqlite3 *db = NULL;
	sqlite3_stmt *stmt = NULL;
	char token[64] = "";
	int64_t quarter = (int64_t)start / 900;
	int rc, ret = 0;
	bool exists = false;

	if (thumb_token_out && thumb_token_len)
		thumb_token_out[0] = '\0';

	if (camera_id < 0 || stop <= start)
		return -EINVAL;

	if (dry_run)
		return 0;

	ret = load_sqlite_api();
	if (ret)
		return ret;

	if (thumb && thumb->data && thumb->len) {
		ret = append_thumb_container(camera_dir, camera_id, start, thumb,
					     token, sizeof(token));
		if (ret)
			fprintf(stderr, "event_db: thumb write warning (%d), continuing without thumb\n",
				ret);
	}

	rc = g_sql.open_v2(db_path, &db, SQLITE_OPEN_READWRITE, NULL);
	if (rc != SQLITE_OK) {
		fprintf(stderr, "event_db: failed to open %s: %s\n",
			db_path, db ? g_sql.errmsg(db) : "oom");
		if (db)
			g_sql.close(db);
		return -EIO;
	}
	g_sql.busy_timeout(db, 5000);

	rc = g_sql.exec(db, "BEGIN IMMEDIATE;", NULL, NULL, NULL);
	if (rc != SQLITE_OK) {
		fprintf(stderr, "event_db: BEGIN failed: %s\n", g_sql.errmsg(db));
		ret = -EBUSY;
		goto out_close;
	}

	/* Idempotency check */
	rc = g_sql.prepare_v2(db,
		"SELECT 1 FROM detection_event_motion "
		"WHERE camera_id = ? AND start_time = ? AND end_time = ? LIMIT 1;",
		-1, &stmt, NULL);
	if (rc == SQLITE_OK) {
		g_sql.bind_int(stmt, 1, camera_id);
		g_sql.bind_int64(stmt, 2, (int64_t)start);
		g_sql.bind_int64(stmt, 3, (int64_t)stop);
		if (g_sql.step(stmt) == SQLITE_ROW)
			exists = true;
		g_sql.finalize(stmt);
		stmt = NULL;
	}

	if (!exists) {
		rc = g_sql.prepare_v2(db,
			"INSERT INTO detection_event_motion "
			"(camera_id, ts_quarter, start_time, end_time, locked, thumb_token, description) "
			"VALUES (?, ?, ?, ?, 0, ?, ?);",
			-1, &stmt, NULL);
		if (rc != SQLITE_OK) {
			fprintf(stderr, "event_db: prepare insert failed: %s\n", g_sql.errmsg(db));
			ret = -EIO;
			goto out_rollback;
		}
		g_sql.bind_int(stmt, 1, camera_id);
		g_sql.bind_int64(stmt, 2, quarter);
		g_sql.bind_int64(stmt, 3, (int64_t)start);
		g_sql.bind_int64(stmt, 4, (int64_t)stop);
		if (token[0])
			g_sql.bind_text(stmt, 5, token, -1, SQLITE_TRANSIENT);
		else
			g_sql.bind_null(stmt, 5);
		if (description && *description)
			g_sql.bind_text(stmt, 6, description, -1, SQLITE_TRANSIENT);
		else
			g_sql.bind_text(stmt, 6, "ss_mpp_motiond", -1, SQLITE_TRANSIENT);

		rc = g_sql.step(stmt);
		g_sql.finalize(stmt);
		stmt = NULL;
		if (rc != SQLITE_DONE) {
			fprintf(stderr, "event_db: insert motion failed: %s\n", g_sql.errmsg(db));
			ret = -EIO;
			goto out_rollback;
		}

		rc = g_sql.prepare_v2(db,
			"INSERT INTO detection_event_motion_count(camera_id, ts_quarter, total) "
			"VALUES (?, ?, 0) ON CONFLICT(camera_id, ts_quarter) DO NOTHING;",
			-1, &stmt, NULL);
		if (rc == SQLITE_OK) {
			g_sql.bind_int(stmt, 1, camera_id);
			g_sql.bind_int64(stmt, 2, quarter);
			g_sql.step(stmt);
			g_sql.finalize(stmt);
			stmt = NULL;
		}

		rc = g_sql.prepare_v2(db,
			"UPDATE detection_event_motion_count SET total = ("
			"  SELECT count(*) FROM detection_event_motion "
			"  WHERE camera_id = ? AND ts_quarter = ?"
			") WHERE camera_id = ? AND ts_quarter = ?;",
			-1, &stmt, NULL);
		if (rc == SQLITE_OK) {
			g_sql.bind_int(stmt, 1, camera_id);
			g_sql.bind_int64(stmt, 2, quarter);
			g_sql.bind_int(stmt, 3, camera_id);
			g_sql.bind_int64(stmt, 4, quarter);
			g_sql.step(stmt);
			g_sql.finalize(stmt);
			stmt = NULL;
		}
	}

	rc = g_sql.exec(db, "COMMIT;", NULL, NULL, NULL);
	if (rc != SQLITE_OK) {
		fprintf(stderr, "event_db: COMMIT failed: %s\n", g_sql.errmsg(db));
		ret = -EIO;
		goto out_rollback;
	}

	if (thumb_token_out && thumb_token_len && token[0])
		snprintf(thumb_token_out, thumb_token_len, "%s", token);
	if (insert_event_center_motion(db_path, camera_id, start, stop,
				       description, token))
		fprintf(stderr, "event_db: event_center.db insert warning\n");
	ret = 0;
	goto out_close;

out_rollback:
	if (stmt)
		g_sql.finalize(stmt);
	g_sql.exec(db, "ROLLBACK;", NULL, NULL, NULL);
out_close:
	g_sql.close(db);
	return ret;
}
