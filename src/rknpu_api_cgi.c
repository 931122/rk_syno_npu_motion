#define _GNU_SOURCE

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <math.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PKG_NAME "RKNPUMotion"
#define PKG_VAR "/var/packages/" PKG_NAME "/var"
#define PKG_TARGET "/var/packages/" PKG_NAME "/target"
#define CONFIG_FILE PKG_VAR "/config.conf"
#define DEFAULT_CONFIG_FILE PKG_TARGET "/etc/config.conf.default"
#define RUN_STATUS_FILE "/run/rk-npu-motion/ss_mpp_motiond.status.json"
#define RUN_PID_FILE "/run/rk-npu-motion/ss_mpp_motiond.pid"
#define STATUS_FILE "/var/log/surveillance/ss_mpp_motiond.status.json"
#define PID_FILE "/var/log/surveillance/ss_mpp_motiond.pid"
#define LEGACY_PID_FILE "/run/ss_mpp_motiond.pid"
#define LOG_FILE "/var/log/surveillance/ss_mpp_motiond.log"
#define CTL_BIN "/usr/local/libexec/rk-npu-motion-ctl"
#define SETUP_CMD "sudo sh " PKG_TARGET "/bin/rk-npu-motion-setup.sh"
#define AUTH_CGI "/usr/syno/synoman/webman/authenticate.cgi"
#define DEFAULT_CLASSES "person,bicycle,car,motorcycle,bus,truck,cat,dog"

struct sbuf {
	char *data;
	size_t len;
	size_t cap;
};

static void sb_init(struct sbuf *sb)
{
	sb->cap = 4096;
	sb->len = 0;
	sb->data = malloc(sb->cap);
	if (sb->data)
		sb->data[0] = '\0';
}

static void sb_reserve(struct sbuf *sb, size_t extra)
{
	size_t need = sb->len + extra + 1;
	size_t ncap;
	char *p;

	if (!sb->data || need <= sb->cap)
		return;
	ncap = sb->cap ? sb->cap : 4096;
	while (ncap < need)
		ncap *= 2;
	p = realloc(sb->data, ncap);
	if (!p)
		return;
	sb->data = p;
	sb->cap = ncap;
}

static void sb_addn(struct sbuf *sb, const char *s, size_t n)
{
	if (!sb->data || !s || !n)
		return;
	sb_reserve(sb, n);
	if (sb->len + n + 1 > sb->cap)
		return;
	memcpy(sb->data + sb->len, s, n);
	sb->len += n;
	sb->data[sb->len] = '\0';
}

static void sb_adds(struct sbuf *sb, const char *s)
{
	if (s)
		sb_addn(sb, s, strlen(s));
}

static void sb_addc(struct sbuf *sb, char c)
{
	sb_addn(sb, &c, 1);
}

static void sb_addf(struct sbuf *sb, const char *fmt, ...)
{
	char tmp[512];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
	va_end(ap);
	if (n <= 0)
		return;
	if ((size_t)n < sizeof(tmp)) {
		sb_addn(sb, tmp, (size_t)n);
	} else {
		char *big = malloc((size_t)n + 1);
		if (!big)
			return;
		va_start(ap, fmt);
		vsnprintf(big, (size_t)n + 1, fmt, ap);
		va_end(ap);
		sb_addn(sb, big, (size_t)n);
		free(big);
	}
}

static void sb_add_json_strn(struct sbuf *sb, const char *s, size_t n)
{
	size_t i;

	sb_addc(sb, '"');
	if (s) {
		for (i = 0; i < n; i++) {
			unsigned char c = (unsigned char)s[i];
			switch (c) {
			case '"': sb_adds(sb, "\\\""); break;
			case '\\': sb_adds(sb, "\\\\"); break;
			case '\b': sb_adds(sb, "\\b"); break;
			case '\f': sb_adds(sb, "\\f"); break;
			case '\n': sb_adds(sb, "\\n"); break;
			case '\r': sb_adds(sb, "\\r"); break;
			case '\t': sb_adds(sb, "\\t"); break;
			default:
				if (c < 0x20)
					sb_addf(sb, "\\u%04x", c);
				else
					sb_addc(sb, (char)c);
				break;
			}
		}
	}
	sb_addc(sb, '"');
}

static void sb_add_json_str(struct sbuf *sb, const char *s)
{
	sb_add_json_strn(sb, s ? s : "", s ? strlen(s) : 0);
}

static void send_response(const char *status, const struct sbuf *sb)
{
	printf("Status: %s\r\n"
	       "Content-Type: application/json; charset=utf-8\r\n"
	       "Cache-Control: no-store\r\n"
	       "Content-Length: %zu\r\n\r\n",
	       status, sb->len);
	if (sb->len > 0 && sb->data)
		fwrite(sb->data, 1, sb->len, stdout);
	fflush(stdout);
	exit(0);
}

static void send_error(const char *status, const char *msg)
{
	struct sbuf sb;

	sb_init(&sb);
	sb_adds(&sb, "{\"ok\":false,\"error\":");
	sb_add_json_str(&sb, msg);
	sb_addc(&sb, '}');
	send_response(status, &sb);
}

static char *trim_inplace(char *s)
{
	char *e;

	while (*s && isspace((unsigned char)*s))
		s++;
	e = s + strlen(s);
	while (e > s && isspace((unsigned char)e[-1]))
		*--e = '\0';
	return s;
}

static bool parse_bool_str(const char *s, bool def)
{
	if (!s)
		return def;
	while (*s && isspace((unsigned char)*s))
		s++;
	if (!strcasecmp(s, "1") || !strcasecmp(s, "true") ||
	    !strcasecmp(s, "yes") || !strcasecmp(s, "on"))
		return true;
	if (!strcasecmp(s, "0") || !strcasecmp(s, "false") ||
	    !strcasecmp(s, "no") || !strcasecmp(s, "off"))
		return false;
	return def;
}

static int run_subproc(const char *path, char *const argv[],
		       char *out, size_t out_len, bool merge_stderr)
{
	int pfd[2];
	pid_t pid;
	int status = 0;
	size_t used = 0;

	if (out && out_len)
		out[0] = '\0';
	if (pipe(pfd) != 0)
		return -1;

	pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return -1;
	}
	if (pid == 0) {
		int devnull = open("/dev/null", O_RDWR);
		close(pfd[0]);
		dup2(pfd[1], STDOUT_FILENO);
		if (merge_stderr)
			dup2(pfd[1], STDERR_FILENO);
		else if (devnull >= 0)
			dup2(devnull, STDERR_FILENO);
		if (devnull >= 0) {
			dup2(devnull, STDIN_FILENO);
			close(devnull);
		}
		close(pfd[1]);
		execv(path, argv);
		execvp(argv[0], argv);
		_exit(127);
	}

	close(pfd[1]);
	while (1) {
		char buf[512];
		ssize_t n = read(pfd[0], buf, sizeof(buf));
		if (n < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (n == 0)
			break;
		if (out && used + 1 < out_len) {
			size_t cp = (size_t)n;
			if (cp > out_len - 1 - used)
				cp = out_len - 1 - used;
			memcpy(out + used, buf, cp);
			used += cp;
			out[used] = '\0';
		}
	}
	close(pfd[0]);
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	if (WIFEXITED(status))
		return WEXITSTATUS(status);
	return -1;
}

static bool user_is_admin(const char *user)
{
	struct group *gr;
	struct passwd *pw;
	gid_t groups[64];
	int ngroups = 64;
	int i;

	if (!user || !*user)
		return false;
	if (!strcmp(user, "root"))
		return true;

	gr = getgrnam("administrators");
	if (!gr)
		return false;
	if (gr->gr_mem) {
		for (i = 0; gr->gr_mem[i]; i++) {
			if (!strcmp(gr->gr_mem[i], user))
				return true;
		}
	}
	pw = getpwnam(user);
	if (pw) {
		if (pw->pw_gid == gr->gr_gid)
			return true;
		if (getgrouplist(user, pw->pw_gid, groups, &ngroups) >= 0) {
			for (i = 0; i < ngroups; i++) {
				if (groups[i] == gr->gr_gid)
					return true;
			}
		}
	}
	return false;
}

static bool authenticate_admin(char *user_out, size_t len)
{
	char buf[256];
	char *argv[] = { (char *)AUTH_CGI, NULL };
	char *u;

	if (access(AUTH_CGI, X_OK) != 0)
		return false;
	run_subproc(AUTH_CGI, argv, buf, sizeof(buf), false);
	u = trim_inplace(buf);
	if (!*u || !user_is_admin(u))
		return false;
	snprintf(user_out, len, "%s", u);
	return true;
}

struct app_config {
	bool enabled;
	char detector[16];
	char classes[256];
	bool use_native_cfg;
	bool prefilter;
	bool rga;
	int diff_interval_ms;
	int npu_interval_ms;
	int threshold;
	int ratio_permille;
	bool ratio_explicit;
	double conf_threshold;
	bool conf_explicit;
	double nms_threshold;
	int event_seconds;
	int cooldown;
	int write_lag;
	bool reclog_only;
	bool verbose;
	char force_cams[256];
	char exclude_cams[256];
};

static void config_set_defaults(struct app_config *c)
{
	memset(c, 0, sizeof(*c));
	c->enabled = true;
	snprintf(c->detector, sizeof(c->detector), "auto");
	snprintf(c->classes, sizeof(c->classes), "%s", DEFAULT_CLASSES);
	c->use_native_cfg = true;
	c->prefilter = true;
	c->rga = true;
	c->diff_interval_ms = 200;
	c->npu_interval_ms = 500;
	c->threshold = 16;
	c->ratio_permille = 3;
	c->ratio_explicit = false;
	c->conf_threshold = 0.45;
	c->conf_explicit = false;
	c->nms_threshold = 0.45;
	c->event_seconds = 10;
	c->cooldown = 30;
	c->write_lag = 40;
	c->reclog_only = false;
	c->verbose = false;
	c->force_cams[0] = '\0';
	c->exclude_cams[0] = '\0';
}

static void sanitize_classes(const char *in, char *out, size_t out_len)
{
	char tmp[256];
	char *tok, *saveptr = NULL;
	char seen[32][40];
	int nseen = 0;

	if (!in || !*in) {
		snprintf(out, out_len, "%s", DEFAULT_CLASSES);
		return;
	}
	snprintf(tmp, sizeof(tmp), "%s", in);
	tok = trim_inplace(tmp);
	if (!*tok) {
		snprintf(out, out_len, "%s", DEFAULT_CLASSES);
		return;
	}
	if (!strcasecmp(tok, "all")) {
		snprintf(out, out_len, "all");
		return;
	}

	out[0] = '\0';
	for (tok = strtok_r(tmp, ",", &saveptr); tok; tok = strtok_r(NULL, ",", &saveptr)) {
		char clean[40];
		size_t ci = 0;
		char *p = trim_inplace(tok);
		bool dup = false;
		int i;

		for (; *p && ci + 1 < sizeof(clean); p++) {
			unsigned char ch = (unsigned char)*p;
			if (isalnum(ch) || ch == ' ' || ch == '_' || ch == '-')
				clean[ci++] = (char)ch;
		}
		clean[ci] = '\0';
		if (!clean[0])
			continue;
		for (i = 0; i < nseen; i++) {
			if (!strcmp(seen[i], clean)) {
				dup = true;
				break;
			}
		}
		if (dup)
			continue;
		if (nseen < 32)
			snprintf(seen[nseen++], sizeof(seen[0]), "%s", clean);
		if (out[0])
			strncat(out, ",", out_len - strlen(out) - 1);
		strncat(out, clean, out_len - strlen(out) - 1);
	}
	if (!out[0])
		snprintf(out, out_len, "%s", DEFAULT_CLASSES);
}

static int cmp_int(const void *a, const void *b)
{
	int ia = *(const int *)a;
	int ib = *(const int *)b;
	return (ia > ib) - (ia < ib);
}

static void sanitize_cam_id_list(const char *in, char *out, size_t out_len)
{
	char tmp[256];
	char *p, *tok, *saveptr = NULL;
	int ids[128];
	int nids = 0, i;

	out[0] = '\0';
	if (!in || !*in)
		return;
	snprintf(tmp, sizeof(tmp), "%s", in);
	p = trim_inplace(tmp);
	if (!*p)
		return;
	if (!strcasecmp(p, "all") || !strcmp(p, "*")) {
		snprintf(out, out_len, "all");
		return;
	}

	for (tok = strtok_r(p, ",", &saveptr); tok; tok = strtok_r(NULL, ",", &saveptr)) {
		char *t = trim_inplace(tok);
		char *end = NULL;
		long v;
		bool dup = false;

		if (!*t)
			continue;
		errno = 0;
		v = strtol(t, &end, 10);
		if (errno || end == t || *end || v <= 0 || v >= 100000)
			continue;
		for (i = 0; i < nids; i++) {
			if (ids[i] == (int)v) {
				dup = true;
				break;
			}
		}
		if (!dup && nids < 128)
			ids[nids++] = (int)v;
	}
	qsort(ids, (size_t)nids, sizeof(int), cmp_int);
	for (i = 0; i < nids; i++) {
		char num[16];
		snprintf(num, sizeof(num), "%s%d", i ? "," : "", ids[i]);
		strncat(out, num, out_len - strlen(out) - 1);
	}
}

static void load_config(struct app_config *c)
{
	const char *path = access(CONFIG_FILE, R_OK) == 0 ? CONFIG_FILE : DEFAULT_CONFIG_FILE;
	FILE *fp;
	char line[512];

	config_set_defaults(c);
	fp = fopen(path, "r");
	if (!fp)
		return;

	while (fgets(line, sizeof(line), fp)) {
		char *eq, *k, *v;
		char *p = trim_inplace(line);

		if (!*p || *p == '#' || *p == ';')
			continue;
		eq = strchr(p, '=');
		if (!eq)
			continue;
		*eq = '\0';
		k = trim_inplace(p);
		v = trim_inplace(eq + 1);

		if (!strcmp(k, "enabled")) c->enabled = parse_bool_str(v, c->enabled);
		else if (!strcmp(k, "use_native_cfg")) c->use_native_cfg = parse_bool_str(v, c->use_native_cfg);
		else if (!strcmp(k, "prefilter")) c->prefilter = parse_bool_str(v, c->prefilter);
		else if (!strcmp(k, "rga")) c->rga = parse_bool_str(v, c->rga);
		else if (!strcmp(k, "ratio_explicit")) c->ratio_explicit = parse_bool_str(v, c->ratio_explicit);
		else if (!strcmp(k, "conf_explicit")) c->conf_explicit = parse_bool_str(v, c->conf_explicit);
		else if (!strcmp(k, "reclog_only")) c->reclog_only = parse_bool_str(v, c->reclog_only);
		else if (!strcmp(k, "verbose")) c->verbose = parse_bool_str(v, c->verbose);
		else if (!strcmp(k, "detector")) {
			if (!strcmp(v, "auto") || !strcmp(v, "rknn") || !strcmp(v, "diff"))
				snprintf(c->detector, sizeof(c->detector), "%s", v);
		} else if (!strcmp(k, "classes")) {
			snprintf(c->classes, sizeof(c->classes), "%s", v);
		} else if (!strcmp(k, "force_cams")) {
			sanitize_cam_id_list(v, c->force_cams, sizeof(c->force_cams));
		} else if (!strcmp(k, "exclude_cams")) {
			sanitize_cam_id_list(v, c->exclude_cams, sizeof(c->exclude_cams));
		} else if (!strcmp(k, "diff_interval_ms")) {
			int iv = atoi(v);
			if (iv >= 0 && iv <= 10000) c->diff_interval_ms = iv;
		} else if (!strcmp(k, "npu_interval_ms")) {
			int iv = atoi(v);
			if (iv >= 0 && iv <= 60000) c->npu_interval_ms = iv;
		} else if (!strcmp(k, "threshold")) {
			int iv = atoi(v);
			if (iv >= 1 && iv <= 255) c->threshold = iv;
		} else if (!strcmp(k, "ratio_permille")) {
			int iv = atoi(v);
			if (iv >= 1 && iv <= 1000) c->ratio_permille = iv;
		} else if (!strcmp(k, "event_seconds")) {
			int iv = atoi(v);
			if (iv >= 1 && iv <= 300) c->event_seconds = iv;
		} else if (!strcmp(k, "cooldown")) {
			int iv = atoi(v);
			if (iv >= 0 && iv <= 3600) c->cooldown = iv;
		} else if (!strcmp(k, "write_lag")) {
			int iv = atoi(v);
			if (iv >= 0 && iv <= 600) c->write_lag = iv;
		} else if (!strcmp(k, "conf_threshold")) {
			double fv = atof(v);
			if (fv >= 0.10 && fv <= 0.95) c->conf_threshold = round(fv * 100.0) / 100.0;
		} else if (!strcmp(k, "nms_threshold")) {
			double fv = atof(v);
			if (fv >= 0.10 && fv <= 0.95) c->nms_threshold = round(fv * 100.0) / 100.0;
		}
	}
	fclose(fp);
}

static void sb_append_config(struct sbuf *sb, const struct app_config *c)
{
	sb_adds(sb, "{");
	sb_addf(sb, "\"enabled\":%s,", c->enabled ? "true" : "false");
	sb_adds(sb, "\"detector\":"); sb_add_json_str(sb, c->detector); sb_addc(sb, ',');
	sb_adds(sb, "\"classes\":"); sb_add_json_str(sb, c->classes); sb_addc(sb, ',');
	sb_addf(sb, "\"use_native_cfg\":%s,", c->use_native_cfg ? "true" : "false");
	sb_addf(sb, "\"prefilter\":%s,", c->prefilter ? "true" : "false");
	sb_addf(sb, "\"rga\":%s,", c->rga ? "true" : "false");
	sb_addf(sb, "\"diff_interval_ms\":%d,", c->diff_interval_ms);
	sb_addf(sb, "\"npu_interval_ms\":%d,", c->npu_interval_ms);
	sb_addf(sb, "\"threshold\":%d,", c->threshold);
	sb_addf(sb, "\"ratio_permille\":%d,", c->ratio_permille);
	sb_addf(sb, "\"ratio_explicit\":%s,", c->ratio_explicit ? "true" : "false");
	sb_addf(sb, "\"conf_threshold\":%.2f,", c->conf_threshold);
	sb_addf(sb, "\"conf_explicit\":%s,", c->conf_explicit ? "true" : "false");
	sb_addf(sb, "\"nms_threshold\":%.2f,", c->nms_threshold);
	sb_addf(sb, "\"event_seconds\":%d,", c->event_seconds);
	sb_addf(sb, "\"cooldown\":%d,", c->cooldown);
	sb_addf(sb, "\"write_lag\":%d,", c->write_lag);
	sb_addf(sb, "\"reclog_only\":%s,", c->reclog_only ? "true" : "false");
	sb_addf(sb, "\"verbose\":%s,", c->verbose ? "true" : "false");
	sb_adds(sb, "\"force_cams\":"); sb_add_json_str(sb, c->force_cams); sb_addc(sb, ',');
	sb_adds(sb, "\"exclude_cams\":"); sb_add_json_str(sb, c->exclude_cams);
	sb_addc(sb, '}');
}

static bool write_config_file(const struct app_config *c, char *err, size_t err_len)
{
	char tmp[PATH_MAX];
	char ts[64];
	time_t now = time(NULL);
	struct tm tm;
	FILE *fp;

	mkdir(PKG_VAR, 0755);
	localtime_r(&now, &tm);
	strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm);

	snprintf(tmp, sizeof(tmp), "%s.tmp.%d", CONFIG_FILE, (int)getpid());
	fp = fopen(tmp, "w");
	if (!fp) {
		snprintf(err, err_len, "写入配置失败: %s", strerror(errno));
		return false;
	}
	fprintf(fp,
		"# RKNPUMotion configuration (managed by DSM Web UI)\n"
		"# Updated: %s\n"
		"enabled=%d\n"
		"detector=%s\n"
		"classes=%s\n"
		"use_native_cfg=%d\n"
		"prefilter=%d\n"
		"rga=%d\n"
		"diff_interval_ms=%d\n"
		"npu_interval_ms=%d\n"
		"threshold=%d\n"
		"ratio_permille=%d\n"
		"ratio_explicit=%d\n"
		"conf_threshold=%.2f\n"
		"conf_explicit=%d\n"
		"nms_threshold=%.2f\n"
		"event_seconds=%d\n"
		"cooldown=%d\n"
		"write_lag=%d\n"
		"reclog_only=%d\n"
		"verbose=%d\n"
		"force_cams=%s\n"
		"exclude_cams=%s\n",
		ts,
		c->enabled ? 1 : 0,
		c->detector,
		c->classes,
		c->use_native_cfg ? 1 : 0,
		c->prefilter ? 1 : 0,
		c->rga ? 1 : 0,
		c->diff_interval_ms,
		c->npu_interval_ms,
		c->threshold,
		c->ratio_permille,
		c->ratio_explicit ? 1 : 0,
		c->conf_threshold,
		c->conf_explicit ? 1 : 0,
		c->nms_threshold,
		c->event_seconds,
		c->cooldown,
		c->write_lag,
		c->reclog_only ? 1 : 0,
		c->verbose ? 1 : 0,
		c->force_cams,
		c->exclude_cams);
	if (fclose(fp) != 0) {
		unlink(tmp);
		snprintf(err, err_len, "写入配置失败: %s", strerror(errno));
		return false;
	}
	chmod(tmp, 0644);
	if (rename(tmp, CONFIG_FILE) != 0) {
		unlink(tmp);
		snprintf(err, err_len, "保存配置失败: %s", strerror(errno));
		return false;
	}
	return true;
}

static bool run_ctl(const char *cmd, char *out, size_t out_len)
{
	char *argv[] = { "sudo", "-n", (char *)CTL_BIN, (char *)cmd, NULL };
	int rc;

	if (out && out_len)
		out[0] = '\0';
	if (strcmp(cmd, "start") && strcmp(cmd, "stop") &&
	    strcmp(cmd, "reload") && strcmp(cmd, "status") &&
	    strcmp(cmd, "check")) {
		snprintf(out, out_len, "invalid command");
		return false;
	}
	if (access(CTL_BIN, X_OK) != 0) {
		snprintf(out, out_len, "ctl helper not installed");
		return false;
	}
	rc = run_subproc("/usr/bin/sudo", argv, out, out_len, true);
	if (out)
		trim_inplace(out);
	return rc == 0;
}

static bool read_small_file(const char *path, char *buf, size_t len)
{
	int fd;
	ssize_t n;

	if (len == 0)
		return false;
	buf[0] = '\0';
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	n = read(fd, buf, len - 1);
	close(fd);
	if (n <= 0)
		return false;
	buf[n] = '\0';
	return true;
}

static int check_pid_running(const char *pid_path)
{
	char buf[64], cmd_path[64], cmdline[512];
	char *p, *end = NULL;
	long pid;
	int fd;
	ssize_t n, i;

	if (!read_small_file(pid_path, buf, sizeof(buf)))
		return 0;
	p = trim_inplace(buf);
	if (!*p)
		return 0;
	pid = strtol(p, &end, 10);
	if (end == p || *end || pid <= 1 || pid > INT_MAX)
		return 0;

	snprintf(cmd_path, sizeof(cmd_path), "/proc/%ld/cmdline", pid);
	fd = open(cmd_path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return 0;
	n = read(fd, cmdline, sizeof(cmdline) - 1);
	close(fd);
	if (n <= 0)
		return 0;
	for (i = 0; i < n; i++) {
		if (cmdline[i] == '\0')
			cmdline[i] = ' ';
	}
	cmdline[n] = '\0';
	return strstr(cmdline, "ss_mpp_motiond") ? (int)pid : 0;
}

static bool read_long_file(const char *path, long *out)
{
	char buf[64];
	char *p, *end = NULL;
	long v;

	if (!read_small_file(path, buf, sizeof(buf)))
		return false;
	p = trim_inplace(buf);
	if (!*p)
		return false;
	errno = 0;
	v = strtol(p, &end, 10);
	if (errno || end == p || *end)
		return false;
	*out = v;
	return true;
}

static void sb_append_system_metrics(struct sbuf *sb)
{
	long npu_freq = 0, npu_max = 0, vdec_freq = 0, temp_raw = 0;
	bool has_npu = read_long_file("/sys/class/devfreq/fde40000.npu/cur_freq", &npu_freq);
	bool has_npu_max = read_long_file("/sys/class/devfreq/fde40000.npu/max_freq", &npu_max);
	bool has_vdec = read_long_file("/sys/class/devfreq/fdf80200.rkvdec/cur_freq", &vdec_freq);
	bool has_temp = read_long_file("/sys/class/thermal/thermal_zone0/temp", &temp_raw);
	long mem_total_kb = -1, mem_avail_kb = -1;
	FILE *fp;
	char line[128];

	fp = fopen("/proc/meminfo", "r");
	if (fp) {
		while (fgets(line, sizeof(line), fp)) {
			if (!strncmp(line, "MemTotal:", 9))
				mem_total_kb = strtol(line + 9, NULL, 10);
			else if (!strncmp(line, "MemAvailable:", 13))
				mem_avail_kb = strtol(line + 13, NULL, 10);
			if (mem_total_kb >= 0 && mem_avail_kb >= 0)
				break;
		}
		fclose(fp);
	}

	sb_adds(sb, "{");
	sb_addf(sb, "\"rga_dev\":%s,", access("/dev/rga", F_OK) == 0 ? "true" : "false");
	sb_addf(sb, "\"mpp_dev\":%s,", access("/dev/mpp_service", F_OK) == 0 ? "true" : "false");
	sb_addf(sb, "\"dma32_heap\":%s,", access("/dev/dma_heap/system-dma32", F_OK) == 0 ? "true" : "false");
	if (has_npu) sb_addf(sb, "\"npu_freq_mhz\":%ld,", npu_freq / 1000000L);
	else sb_adds(sb, "\"npu_freq_mhz\":null,");
	if (has_npu_max) sb_addf(sb, "\"npu_max_mhz\":%ld,", npu_max / 1000000L);
	else sb_adds(sb, "\"npu_max_mhz\":null,");
	if (has_vdec) sb_addf(sb, "\"vdec_freq_mhz\":%ld,", vdec_freq / 1000000L);
	else sb_adds(sb, "\"vdec_freq_mhz\":null,");
	if (has_temp) sb_addf(sb, "\"soc_temp_c\":%.1f,", (double)temp_raw / 1000.0);
	else sb_adds(sb, "\"soc_temp_c\":null,");
	if (mem_total_kb >= 0) sb_addf(sb, "\"mem_total_mb\":%ld,", mem_total_kb / 1024L);
	else sb_adds(sb, "\"mem_total_mb\":null,");
	if (mem_avail_kb >= 0) sb_addf(sb, "\"mem_avail_mb\":%ld", mem_avail_kb / 1024L);
	else sb_adds(sb, "\"mem_avail_mb\":null");
	sb_addc(sb, '}');
}

static void sb_append_status_file(struct sbuf *sb)
{
	const char *path = RUN_STATUS_FILE;
	struct stat st;
	int fd;
	char *buf;
	ssize_t n;
	size_t s = 0, e;

	if (stat(path, &st) != 0 || st.st_size <= 2 || st.st_size > 262144) {
		path = STATUS_FILE;
		if (stat(path, &st) != 0 || st.st_size <= 2 || st.st_size > 262144) {
			sb_adds(sb, "null");
			return;
		}
	}
	buf = malloc((size_t)st.st_size + 1);
	if (!buf) {
		sb_adds(sb, "null");
		return;
	}
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		free(buf);
		sb_adds(sb, "null");
		return;
	}
	n = read(fd, buf, (size_t)st.st_size);
	close(fd);
	if (n <= 2) {
		free(buf);
		sb_adds(sb, "null");
		return;
	}
	buf[n] = '\0';
	e = (size_t)n;
	while (s < e && isspace((unsigned char)buf[s]))
		s++;
	while (e > s && isspace((unsigned char)buf[e - 1]))
		e--;
	if (e - s >= 2 && buf[s] == '{' && buf[e - 1] == '}')
		sb_addn(sb, buf + s, e - s);
	else
		sb_adds(sb, "null");
	free(buf);
}

static void sb_append_daemon_status(struct sbuf *sb, bool check_auth)
{
	int pid = check_pid_running(RUN_PID_FILE);
	if (!pid)
		pid = check_pid_running(PID_FILE);
	int legacy_pid = pid ? 0 : check_pid_running(LEGACY_PID_FILE);
	bool running = (pid > 0 || legacy_pid > 0);
	char ctl_msg[256] = "";
	bool ctl_ok;

	if (check_auth || !running)
		ctl_ok = run_ctl("check", ctl_msg, sizeof(ctl_msg));
	else
		ctl_ok = (access(CTL_BIN, X_OK) == 0);

	sb_adds(sb, "{");
	sb_addf(sb, "\"running\":%s,", running ? "true" : "false");
	sb_addf(sb, "\"pid\":%d,", pid ? pid : legacy_pid);
	sb_addf(sb, "\"legacy_mode\":%s,", (legacy_pid && !pid) ? "true" : "false");
	sb_addf(sb, "\"authorized\":%s,", ctl_ok ? "true" : "false");
	sb_adds(sb, "\"auth_detail\":"); sb_add_json_str(sb, ctl_msg); sb_addc(sb, ',');
	sb_adds(sb, "\"setup_cmd\":"); sb_add_json_str(sb, SETUP_CMD); sb_addc(sb, ',');
	sb_adds(sb, "\"status\":"); sb_append_status_file(sb); sb_addc(sb, ',');
	sb_adds(sb, "\"system\":"); sb_append_system_metrics(sb);
	sb_addc(sb, '}');
}

static void handle_logs(int max_lines)
{
	struct sbuf sb;
	int fd;
	off_t sz;
	size_t read_sz;
	char *buf;
	ssize_t n;
	const char **lines = NULL;
	size_t nlines = 0, cap = 0, i, start;

	sb_init(&sb);
	sb_adds(&sb, "{\"ok\":true,\"log_file\":");
	sb_add_json_str(&sb, LOG_FILE);
	sb_adds(&sb, ",\"lines\":[");

	fd = open(LOG_FILE, O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		sz = lseek(fd, 0, SEEK_END);
		if (sz > 0) {
			read_sz = (size_t)(sz > 65536 ? 65536 : sz);
			lseek(fd, sz - (off_t)read_sz, SEEK_SET);
			buf = malloc(read_sz + 1);
			if (buf) {
				n = read(fd, buf, read_sz);
				if (n > 0) {
					char *p = buf;
					buf[n] = '\0';
					while (p < buf + n) {
						char *nl = strchr(p, '\n');
						size_t llen;
						if (nl) {
							*nl = '\0';
							llen = (size_t)(nl - p);
						} else {
							llen = strlen(p);
						}
						if (llen > 0 && p[llen - 1] == '\r')
							p[--llen] = '\0';
						if (nlines == cap) {
							size_t nc = cap ? cap * 2 : 256;
							const char **tmp = realloc(lines, nc * sizeof(*lines));
							if (!tmp)
								break;
							lines = tmp;
							cap = nc;
						}
						lines[nlines++] = p;
						if (!nl)
							break;
						p = nl + 1;
					}
					start = nlines > (size_t)max_lines ? nlines - (size_t)max_lines : 0;
					for (i = start; i < nlines; i++) {
						if (i > start)
							sb_addc(&sb, ',');
						sb_add_json_str(&sb, lines[i]);
					}
					free(lines);
				}
				free(buf);
			}
		}
		close(fd);
	}

	sb_adds(&sb, "]}");
	send_response("200 OK", &sb);
}

static bool get_query_param(const char *name, char *out, size_t out_len)
{
	const char *qs = getenv("QUERY_STRING");
	size_t nlen = strlen(name);

	if (out && out_len)
		out[0] = '\0';
	if (!qs)
		return false;

	while (*qs) {
		const char *amp = strchr(qs, '&');
		size_t plen = amp ? (size_t)(amp - qs) : strlen(qs);
		if (plen > nlen && !strncmp(qs, name, nlen) && qs[nlen] == '=') {
			size_t vlen = plen - nlen - 1;
			if (vlen >= out_len)
				vlen = out_len - 1;
			memcpy(out, qs + nlen + 1, vlen);
			out[vlen] = '\0';
			return true;
		}
		if (!amp)
			break;
		qs = amp + 1;
	}
	return false;
}

/* Minimal flat JSON object parser for POST /api.cgi?action=save */
static const char *skip_ws(const char *p)
{
	while (*p && isspace((unsigned char)*p))
		p++;
	return p;
}

static const char *parse_json_string(const char *p, char *out, size_t out_len)
{
	size_t i = 0;

	if (*p != '"')
		return NULL;
	p++;
	while (*p && *p != '"') {
		char ch = *p++;
		if (ch == '\\' && *p) {
			char esc = *p++;
			switch (esc) {
			case '"': ch = '"'; break;
			case '\\': ch = '\\'; break;
			case '/': ch = '/'; break;
			case 'n': ch = '\n'; break;
			case 'r': ch = '\r'; break;
			case 't': ch = '\t'; break;
			default: ch = esc; break;
			}
		}
		if (i + 1 < out_len)
			out[i++] = ch;
	}
	if (*p != '"')
		return NULL;
	out[i] = '\0';
	return p + 1;
}

static bool parse_int_strict(const char *s, int *out)
{
	char *end = NULL;
	long v;

	if (!s || !*s)
		return false;
	errno = 0;
	v = strtol(s, &end, 10);
	if (errno || end == s || *end || v < INT_MIN || v > INT_MAX)
		return false;
	*out = (int)v;
	return true;
}

static bool parse_double_strict(const char *s, double *out)
{
	char *end = NULL;
	double v;

	if (!s || !*s)
		return false;
	errno = 0;
	v = strtod(s, &end);
	if (errno || end == s || *end || !isfinite(v))
		return false;
	*out = v;
	return true;
}

static bool apply_config_kv(struct app_config *cfg, const char *k,
			    const char *val, bool is_bool, bool bval,
			    char *err, size_t err_len)
{
	int iv;
	double fv;

	if (!strcmp(k, "enabled")) cfg->enabled = is_bool ? bval : parse_bool_str(val, cfg->enabled);
	else if (!strcmp(k, "use_native_cfg")) cfg->use_native_cfg = is_bool ? bval : parse_bool_str(val, cfg->use_native_cfg);
	else if (!strcmp(k, "prefilter")) cfg->prefilter = is_bool ? bval : parse_bool_str(val, cfg->prefilter);
	else if (!strcmp(k, "rga")) cfg->rga = is_bool ? bval : parse_bool_str(val, cfg->rga);
	else if (!strcmp(k, "ratio_explicit")) cfg->ratio_explicit = is_bool ? bval : parse_bool_str(val, cfg->ratio_explicit);
	else if (!strcmp(k, "conf_explicit")) cfg->conf_explicit = is_bool ? bval : parse_bool_str(val, cfg->conf_explicit);
	else if (!strcmp(k, "reclog_only")) cfg->reclog_only = is_bool ? bval : parse_bool_str(val, cfg->reclog_only);
	else if (!strcmp(k, "verbose")) cfg->verbose = is_bool ? bval : parse_bool_str(val, cfg->verbose);
	else if (!strcmp(k, "detector")) {
		if (strcmp(val, "auto") && strcmp(val, "rknn") && strcmp(val, "diff")) {
			snprintf(err, err_len, "无效的检测后端 detector");
			return false;
		}
		snprintf(cfg->detector, sizeof(cfg->detector), "%s", val);
	} else if (!strcmp(k, "classes")) {
		sanitize_classes(val, cfg->classes, sizeof(cfg->classes));
	} else if (!strcmp(k, "force_cams")) {
		sanitize_cam_id_list(val, cfg->force_cams, sizeof(cfg->force_cams));
	} else if (!strcmp(k, "exclude_cams")) {
		sanitize_cam_id_list(val, cfg->exclude_cams, sizeof(cfg->exclude_cams));
	} else if (!strcmp(k, "diff_interval_ms") || !strcmp(k, "npu_interval_ms") ||
		   !strcmp(k, "threshold") || !strcmp(k, "ratio_permille") ||
		   !strcmp(k, "event_seconds") || !strcmp(k, "cooldown") ||
		   !strcmp(k, "write_lag")) {
		int lo = 0, hi = 0;
		int *dst = NULL;

		if (!parse_int_strict(val, &iv)) {
			snprintf(err, err_len, "参数 %s 必须是整数", k);
			return false;
		}
		if (!strcmp(k, "diff_interval_ms")) { lo = 0; hi = 10000; dst = &cfg->diff_interval_ms; }
		else if (!strcmp(k, "npu_interval_ms")) { lo = 0; hi = 60000; dst = &cfg->npu_interval_ms; }
		else if (!strcmp(k, "threshold")) { lo = 1; hi = 255; dst = &cfg->threshold; }
		else if (!strcmp(k, "ratio_permille")) { lo = 1; hi = 1000; dst = &cfg->ratio_permille; }
		else if (!strcmp(k, "event_seconds")) { lo = 1; hi = 300; dst = &cfg->event_seconds; }
		else if (!strcmp(k, "cooldown")) { lo = 0; hi = 3600; dst = &cfg->cooldown; }
		else if (!strcmp(k, "write_lag")) { lo = 0; hi = 600; dst = &cfg->write_lag; }
		if (iv < lo || iv > hi) {
			snprintf(err, err_len, "参数 %s 超出允许范围 (%d..%d)", k, lo, hi);
			return false;
		}
		*dst = iv;
	} else if (!strcmp(k, "conf_threshold") || !strcmp(k, "nms_threshold")) {
		if (!parse_double_strict(val, &fv)) {
			snprintf(err, err_len, "参数 %s 必须是小数", k);
			return false;
		}
		if (fv < 0.10 || fv > 0.95) {
			snprintf(err, err_len, "参数 %s 超出允许范围 (0.10..0.95)", k);
			return false;
		}
		fv = round(fv * 100.0) / 100.0;
		if (!strcmp(k, "conf_threshold")) cfg->conf_threshold = fv;
		else cfg->nms_threshold = fv;
	}
	return true;
}

static bool apply_post_json(struct app_config *cfg, const char *body,
			    char *err, size_t err_len)
{
	const char *p = skip_ws(body ? body : "");

	if (!*p)
		return true;
	if (*p != '{') {
		snprintf(err, err_len, "无效的 JSON 请求体");
		return false;
	}
	p = skip_ws(p + 1);
	if (*p == '}')
		return true;

	while (*p) {
		char key[64];
		char val[512];
		bool is_bool = false, bval = false;

		p = skip_ws(p);
		p = parse_json_string(p, key, sizeof(key));
		if (!p) {
			snprintf(err, err_len, "JSON 键格式错误");
			return false;
		}
		p = skip_ws(p);
		if (*p != ':') {
			snprintf(err, err_len, "JSON 缺少冒号");
			return false;
		}
		p = skip_ws(p + 1);
		val[0] = '\0';

		if (*p == '"') {
			p = parse_json_string(p, val, sizeof(val));
			if (!p) {
				snprintf(err, err_len, "JSON 字符串格式错误");
				return false;
			}
		} else if (!strncmp(p, "true", 4)) {
			is_bool = true;
			bval = true;
			snprintf(val, sizeof(val), "1");
			p += 4;
		} else if (!strncmp(p, "false", 5)) {
			is_bool = true;
			bval = false;
			snprintf(val, sizeof(val), "0");
			p += 5;
		} else if (!strncmp(p, "null", 4)) {
			val[0] = '\0';
			p += 4;
		} else if (*p == '[') {
			/* Flatten simple array of ints/strings into CSV */
			p = skip_ws(p + 1);
			while (*p && *p != ']') {
				char elem[64] = "";
				if (*p == '"') {
					p = parse_json_string(p, elem, sizeof(elem));
					if (!p)
						return false;
				} else {
					size_t ei = 0;
					while (*p && *p != ',' && *p != ']' && !isspace((unsigned char)*p)) {
						if (ei + 1 < sizeof(elem))
							elem[ei++] = *p;
						p++;
					}
					elem[ei] = '\0';
				}
				if (elem[0]) {
					if (val[0])
						strncat(val, ",", sizeof(val) - strlen(val) - 1);
					strncat(val, elem, sizeof(val) - strlen(val) - 1);
				}
				p = skip_ws(p);
				if (*p == ',')
					p = skip_ws(p + 1);
			}
			if (*p != ']')
				return false;
			p++;
		} else {
			/* Number token */
			size_t vi = 0;
			while (*p && *p != ',' && *p != '}' && !isspace((unsigned char)*p)) {
				if (vi + 1 < sizeof(val))
					val[vi++] = *p;
				p++;
			}
			val[vi] = '\0';
		}

		if (!apply_config_kv(cfg, key, val, is_bool, bval, err, err_len))
			return false;

		p = skip_ws(p);
		if (*p == ',') {
			p++;
			continue;
		}
		if (*p == '}')
			return true;
		snprintf(err, err_len, "JSON 语法错误");
		return false;
	}
	return true;
}

static char *read_post_body(void)
{
	const char *cl = getenv("CONTENT_LENGTH");
	long n = cl ? strtol(cl, NULL, 10) : 0;
	char *buf;
	size_t got = 0;

	if (n <= 0 || n > 262144)
		return strdup("");
	buf = malloc((size_t)n + 1);
	if (!buf)
		return strdup("");
	while (got < (size_t)n) {
		size_t r = fread(buf + got, 1, (size_t)n - got, stdin);
		if (r == 0)
			break;
		got += r;
	}
	buf[got] = '\0';
	return buf;
}

int main(void)
{
	char user[128] = "";
	const char *method;
	char action[64] = "state";
	struct sbuf sb;

	signal(SIGPIPE, SIG_IGN);

	if (!authenticate_admin(user, sizeof(user)))
		send_error("403 Forbidden", "需要 DSM 管理员登录权限");

	method = getenv("REQUEST_METHOD");
	if (!method)
		method = "GET";
	if (!get_query_param("action", action, sizeof(action)) || !action[0])
		snprintf(action, sizeof(action), "state");

	if (!strcasecmp(method, "GET")) {
		if (!strcmp(action, "state")) {
			char poll_s[16] = "";
			bool is_poll = get_query_param("poll", poll_s, sizeof(poll_s)) && !strcmp(poll_s, "1");
			struct app_config cfg;

			load_config(&cfg);
			sb_init(&sb);
			sb_adds(&sb, "{\"ok\":true,\"user\":");
			sb_add_json_str(&sb, user);
			sb_adds(&sb, ",\"config\":");
			sb_append_config(&sb, &cfg);
			sb_adds(&sb, ",\"daemon\":");
			sb_append_daemon_status(&sb, !is_poll);
			sb_addc(&sb, '}');
			send_response("200 OK", &sb);
		} else if (!strcmp(action, "logs")) {
			char lines_s[16] = "";
			int lines = 150;

			if (get_query_param("lines", lines_s, sizeof(lines_s))) {
				int v = atoi(lines_s);
				if (v >= 20 && v <= 500)
					lines = v;
			}
			handle_logs(lines);
		} else {
			char err[128];
			snprintf(err, sizeof(err), "未知 action: %s", action);
			send_error("400 Bad Request", err);
		}
	} else if (!strcasecmp(method, "POST")) {
		char *body = read_post_body();

		if (!strcmp(action, "save")) {
			struct app_config cfg;
			char err[256] = "";
			char reload_msg[256] = "";
			bool reloaded;

			load_config(&cfg);
			if (!apply_post_json(&cfg, body, err, sizeof(err))) {
				free(body);
				send_error("400 Bad Request", err[0] ? err : "参数解析失败");
			}
			free(body);
			if (!write_config_file(&cfg, err, sizeof(err)))
				send_error("400 Bad Request", err);
			reloaded = run_ctl("reload", reload_msg, sizeof(reload_msg));
			sb_init(&sb);
			sb_adds(&sb, "{\"ok\":true,\"config\":");
			sb_append_config(&sb, &cfg);
			sb_addf(&sb, ",\"reloaded\":%s,\"message\":", reloaded ? "true" : "false");
			sb_add_json_str(&sb, reloaded ? "配置已保存并触发热重载"
						      : "配置已保存（守护进程将在数秒内自动检测生效）");
			sb_adds(&sb, ",\"detail\":");
			sb_add_json_str(&sb, reload_msg);
			sb_addc(&sb, '}');
			send_response("200 OK", &sb);
		} else if (!strcmp(action, "reset")) {
			struct app_config cfg;
			char err[256] = "";
			char reload_msg[256] = "";
			bool reloaded;

			free(body);
			config_set_defaults(&cfg);
			if (!write_config_file(&cfg, err, sizeof(err)))
				send_error("500 Internal Server Error", err);
			reloaded = run_ctl("reload", reload_msg, sizeof(reload_msg));
			sb_init(&sb);
			sb_adds(&sb, "{\"ok\":true,\"config\":");
			sb_append_config(&sb, &cfg);
			sb_addf(&sb, ",\"reloaded\":%s,\"message\":", reloaded ? "true" : "false");
			sb_add_json_str(&sb, "已恢复默认参数并热重载");
			sb_addc(&sb, '}');
			send_response("200 OK", &sb);
		} else if (!strcmp(action, "start") || !strcmp(action, "stop") ||
			   !strcmp(action, "restart") || !strcmp(action, "reload")) {
			char msg[256] = "";
			bool ok;

			free(body);
			if (!strcmp(action, "restart")) {
				run_ctl("stop", msg, sizeof(msg));
				usleep(500000);
				ok = run_ctl("start", msg, sizeof(msg));
			} else {
				ok = run_ctl(action, msg, sizeof(msg));
			}
			if (!ok) {
				char err[320];
				if (msg[0])
					snprintf(err, sizeof(err), "%s", msg);
				else
					snprintf(err, sizeof(err), "执行 %s 失败，请先完成一次性权限初始化", action);
				send_error("500 Internal Server Error", err);
			}
			usleep(600000);
			sb_init(&sb);
			sb_adds(&sb, "{\"ok\":true,\"message\":");
			{
				char okmsg[96];
				snprintf(okmsg, sizeof(okmsg), "已执行 %s", action);
				sb_add_json_str(&sb, okmsg);
			}
			sb_adds(&sb, ",\"daemon\":");
			sb_append_daemon_status(&sb, true);
			sb_addc(&sb, '}');
			send_response("200 OK", &sb);
		} else {
			char err[128];
			free(body);
			snprintf(err, sizeof(err), "未知 POST action: %s", action);
			send_error("400 Bad Request", err);
		}
	} else {
		send_error("405 Method Not Allowed", "Method not allowed");
	}

	return 0;
}
