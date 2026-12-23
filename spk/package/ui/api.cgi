#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
DSM 7.x 3rdparty CGI backend for RKNPUMotion SPK.
Authenticates via /usr/syno/synoman/webman/authenticate.cgi and enforces
membership in the DSM 'administrators' group.
"""

import grp
import json
import os
import subprocess
import sys
import time

PKG_NAME = "RKNPUMotion"
PKG_VAR = f"/var/packages/{PKG_NAME}/var"
PKG_TARGET = f"/var/packages/{PKG_NAME}/target"
CONFIG_FILE = os.path.join(PKG_VAR, "config.conf")
DEFAULT_CONFIG_FILE = os.path.join(PKG_TARGET, "etc", "config.conf.default")
STATUS_FILE = "/var/log/surveillance/ss_mpp_motiond.status.json"
PID_FILE = "/var/log/surveillance/ss_mpp_motiond.pid"
LEGACY_PID_FILE = "/run/ss_mpp_motiond.pid"
LOG_FILE = "/var/log/surveillance/ss_mpp_motiond.log"
CTL_BIN = "/usr/local/libexec/rk-npu-motion-ctl"
SETUP_CMD = f"sudo sh {PKG_TARGET}/bin/rk-npu-motion-setup.sh"

DEFAULT_CONFIG = {
    "enabled": True,
    "detector": "auto",
    "classes": "person,bicycle,car,motorcycle,bus,truck,cat,dog",
    "use_native_cfg": True,
    "prefilter": True,
    "rga": True,
    "diff_interval_ms": 200,
    "npu_interval_ms": 500,
    "threshold": 16,
    "ratio_permille": 3,
    "ratio_explicit": False,
    "conf_threshold": 0.45,
    "conf_explicit": False,
    "nms_threshold": 0.45,
    "event_seconds": 10,
    "cooldown": 30,
    "write_lag": 40,
    "reclog_only": False,
    "verbose": False,
    "force_cams": "",
    "exclude_cams": "",
}

BOOL_KEYS = {
    "enabled", "use_native_cfg", "prefilter", "rga",
    "ratio_explicit", "conf_explicit", "reclog_only", "verbose",
}
INT_KEYS = {
    "diff_interval_ms": (0, 10000),
    "npu_interval_ms": (0, 60000),
    "threshold": (1, 255),
    "ratio_permille": (1, 1000),
    "event_seconds": (1, 300),
    "cooldown": (0, 3600),
    "write_lag": (0, 600),
}
FLOAT_KEYS = {
    "conf_threshold": (0.10, 0.95),
    "nms_threshold": (0.10, 0.95),
}


def send_json(data, status="200 OK"):
    body = json.dumps(data, ensure_ascii=False).encode("utf-8")
    sys.stdout.write(f"Status: {status}\r\n")
    sys.stdout.write("Content-Type: application/json; charset=utf-8\r\n")
    sys.stdout.write("Cache-Control: no-store\r\n")
    sys.stdout.write(f"Content-Length: {len(body)}\r\n\r\n")
    sys.stdout.flush()
    sys.stdout.buffer.write(body)
    sys.stdout.buffer.flush()
    sys.exit(0)


def authenticate_admin():
    auth_bin = "/usr/syno/synoman/webman/authenticate.cgi"
    if not os.path.exists(auth_bin):
        return None
    try:
        proc = subprocess.run(
            [auth_bin],
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            timeout=5,
            env=os.environ.copy(),
        )
        user = proc.stdout.decode("utf-8", errors="ignore").strip()
        if not user:
            return None
        try:
            admin_grp = grp.getgrnam("administrators")
            if user in admin_grp.gr_mem or user == "root":
                return user
        except KeyError:
            pass
        # Fallback: check `id -Gn`
        id_proc = subprocess.run(
            ["id", "-Gn", user],
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            timeout=3,
        )
        groups = id_proc.stdout.decode("utf-8", errors="ignore").split()
        if "administrators" in groups:
            return user
    except Exception:
        return None
    return None


def parse_bool(val, default=False):
    if isinstance(val, bool):
        return val
    s = str(val).strip().lower()
    if s in ("1", "true", "yes", "on"):
        return True
    if s in ("0", "false", "no", "off"):
        return False
    return default


def load_config():
    cfg = dict(DEFAULT_CONFIG)
    path = CONFIG_FILE if os.path.exists(CONFIG_FILE) else DEFAULT_CONFIG_FILE
    if not os.path.exists(path):
        return cfg
    try:
        with open(path, "r", encoding="utf-8", errors="ignore") as f:
            for raw in f:
                line = raw.strip()
                if not line or line.startswith("#") or "=" not in line:
                    continue
                k, v = line.split("=", 1)
                k = k.strip()
                v = v.strip()
                if k in BOOL_KEYS:
                    cfg[k] = parse_bool(v, cfg[k])
                elif k in INT_KEYS:
                    try:
                        lo, hi = INT_KEYS[k]
                        iv = int(v)
                        if lo <= iv <= hi:
                            cfg[k] = iv
                    except ValueError:
                        pass
                elif k in FLOAT_KEYS:
                    try:
                        lo, hi = FLOAT_KEYS[k]
                        fv = float(v)
                        if lo <= fv <= hi:
                            cfg[k] = round(fv, 2)
                    except ValueError:
                        pass
                elif k == "detector" and v in ("auto", "rknn", "diff"):
                    cfg[k] = v
                elif k == "classes":
                    cfg[k] = v
                elif k == "force_cams":
                    cfg[k] = sanitize_cam_id_list(v)
                elif k == "exclude_cams":
                    cfg[k] = sanitize_cam_id_list(v)
    except OSError:
        pass
    return cfg


def sanitize_classes(val):
    if not val:
        return DEFAULT_CONFIG["classes"]
    raw = str(val).strip()
    if raw.lower() == "all":
        return "all"
    cleaned = []
    for item in raw.split(","):
        tok = "".join(c for c in item.strip() if c.isalnum() or c in (" ", "_", "-"))
        if tok and tok not in cleaned:
            cleaned.append(tok)
    return ",".join(cleaned) if cleaned else DEFAULT_CONFIG["classes"]


def sanitize_cam_id_list(val):
    if val is None or val == "":
        return ""
    if isinstance(val, list):
        items = [str(x) for x in val]
    else:
        raw = str(val).strip()
        if not raw:
            return ""
        if raw.lower() in ("all", "*"):
            return "all"
        items = raw.split(",")
    ids = []
    for item in items:
        tok = item.strip()
        if tok.isdigit():
            cid = int(tok)
            if 0 < cid < 100000 and cid not in ids:
                ids.append(cid)
    ids.sort()
    return ",".join(str(x) for x in ids)


def save_config(payload):
    cfg = load_config()
    for k in BOOL_KEYS:
        if k in payload:
            cfg[k] = parse_bool(payload[k], cfg[k])
    for k, (lo, hi) in INT_KEYS.items():
        if k in payload:
            try:
                iv = int(payload[k])
            except (TypeError, ValueError):
                return False, f"参数 {k} 必须是整数"
            if iv < lo or iv > hi:
                return False, f"参数 {k} 超出允许范围 ({lo}..{hi})"
            cfg[k] = iv
    for k, (lo, hi) in FLOAT_KEYS.items():
        if k in payload:
            try:
                fv = float(payload[k])
            except (TypeError, ValueError):
                return False, f"参数 {k} 必须是小数"
            if fv < lo or fv > hi:
                return False, f"参数 {k} 超出允许范围 ({lo}..{hi})"
            cfg[k] = round(fv, 2)
    if "detector" in payload:
        det = str(payload["detector"]).strip()
        if det not in ("auto", "rknn", "diff"):
            return False, "无效的检测后端 detector"
        cfg["detector"] = det
    if "classes" in payload:
        cfg["classes"] = sanitize_classes(payload["classes"])
    if "force_cams" in payload:
        cfg["force_cams"] = sanitize_cam_id_list(payload["force_cams"])
    if "exclude_cams" in payload:
        cfg["exclude_cams"] = sanitize_cam_id_list(payload["exclude_cams"])

    lines = [
        "# RKNPUMotion configuration (managed by DSM Web UI)",
        f"# Updated: {time.strftime('%Y-%m-%d %H:%M:%S')}",
        f"enabled={'1' if cfg['enabled'] else '0'}",
        f"detector={cfg['detector']}",
        f"classes={cfg['classes']}",
        f"use_native_cfg={'1' if cfg['use_native_cfg'] else '0'}",
        f"prefilter={'1' if cfg['prefilter'] else '0'}",
        f"rga={'1' if cfg['rga'] else '0'}",
        f"diff_interval_ms={cfg['diff_interval_ms']}",
        f"npu_interval_ms={cfg['npu_interval_ms']}",
        f"threshold={cfg['threshold']}",
        f"ratio_permille={cfg['ratio_permille']}",
        f"ratio_explicit={'1' if cfg['ratio_explicit'] else '0'}",
        f"conf_threshold={cfg['conf_threshold']:.2f}",
        f"conf_explicit={'1' if cfg['conf_explicit'] else '0'}",
        f"nms_threshold={cfg['nms_threshold']:.2f}",
        f"event_seconds={cfg['event_seconds']}",
        f"cooldown={cfg['cooldown']}",
        f"write_lag={cfg['write_lag']}",
        f"reclog_only={'1' if cfg['reclog_only'] else '0'}",
        f"verbose={'1' if cfg['verbose'] else '0'}",
        f"force_cams={cfg['force_cams']}",
        f"exclude_cams={cfg['exclude_cams']}",
        "",
    ]

    try:
        os.makedirs(PKG_VAR, exist_ok=True)
        tmp = f"{CONFIG_FILE}.tmp.{os.getpid()}"
        with open(tmp, "w", encoding="utf-8") as f:
            f.write("\n".join(lines))
        os.chmod(tmp, 0o644)
        os.replace(tmp, CONFIG_FILE)
    except OSError as e:
        return False, f"写入配置失败: {e}"
    return True, cfg


def run_ctl(cmd):
    if cmd not in ("start", "stop", "reload", "status", "check"):
        return False, "invalid command"
    if not os.path.isfile(CTL_BIN):
        return False, "ctl helper not installed"
    try:
        proc = subprocess.run(
            ["sudo", "-n", CTL_BIN, cmd],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=15,
        )
        out = (proc.stdout + proc.stderr).decode("utf-8", errors="ignore").strip()
        return proc.returncode == 0, out
    except Exception as e:
        return False, str(e)


def read_text_file(path):
    try:
        with open(path, "r", encoding="utf-8", errors="ignore") as f:
            return f.read().strip()
    except OSError:
        return ""


def check_pid_running(pid_path):
    raw = read_text_file(pid_path)
    if not raw.isdigit():
        return 0
    pid = int(raw)
    if pid <= 1:
        return 0
    cmd = read_text_file(f"/proc/{pid}/cmdline").replace("\x00", " ")
    if "ss_mpp_motiond" in cmd:
        return pid
    return 0


def read_system_metrics():
    npu_freq = read_text_file("/sys/class/devfreq/fde40000.npu/cur_freq")
    npu_max = read_text_file("/sys/class/devfreq/fde40000.npu/max_freq")
    vdec_freq = read_text_file("/sys/class/devfreq/fdf80200.rkvdec/cur_freq")
    temp_raw = read_text_file("/sys/class/thermal/thermal_zone0/temp")
    temp_c = None
    if temp_raw.lstrip("-").isdigit():
        temp_c = round(int(temp_raw) / 1000.0, 1)

    mem_avail_mb = None
    mem_total_mb = None
    try:
        with open("/proc/meminfo", "r", encoding="utf-8") as f:
            for line in f:
                if line.startswith("MemTotal:"):
                    mem_total_mb = int(line.split()[1]) // 1024
                elif line.startswith("MemAvailable:"):
                    mem_avail_mb = int(line.split()[1]) // 1024
    except OSError:
        pass

    return {
        "rga_dev": os.path.exists("/dev/rga"),
        "mpp_dev": os.path.exists("/dev/mpp_service"),
        "dma32_heap": os.path.exists("/dev/dma_heap/system-dma32"),
        "npu_freq_mhz": int(npu_freq) // 1000000 if npu_freq.isdigit() else None,
        "npu_max_mhz": int(npu_max) // 1000000 if npu_max.isdigit() else None,
        "vdec_freq_mhz": int(vdec_freq) // 1000000 if vdec_freq.isdigit() else None,
        "soc_temp_c": temp_c,
        "mem_total_mb": mem_total_mb,
        "mem_avail_mb": mem_avail_mb,
    }


def read_daemon_status(check_auth=True):
    pid = check_pid_running(PID_FILE)
    legacy_pid = 0 if pid else check_pid_running(LEGACY_PID_FILE)
    running = bool(pid or legacy_pid)
    status_obj = None
    if os.path.exists(STATUS_FILE):
        try:
            with open(STATUS_FILE, "r", encoding="utf-8", errors="ignore") as f:
                status_obj = json.load(f)
        except Exception:
            status_obj = None

    if check_auth or not running:
        ctl_ok, ctl_msg = run_ctl("check")
    else:
        ctl_ok, ctl_msg = os.path.isfile(CTL_BIN), ""
    return {
        "running": running,
        "pid": pid or legacy_pid,
        "legacy_mode": bool(legacy_pid and not pid),
        "authorized": ctl_ok,
        "auth_detail": ctl_msg,
        "setup_cmd": SETUP_CMD,
        "status": status_obj,
        "system": read_system_metrics(),
    }


def tail_log(max_lines=150):
    if not os.path.exists(LOG_FILE):
        return []
    try:
        with open(LOG_FILE, "rb") as f:
            f.seek(0, os.SEEK_END)
            size = f.tell()
            read_sz = min(size, 65536)
            f.seek(size - read_sz)
            chunk = f.read(read_sz).decode("utf-8", errors="replace")
        lines = chunk.splitlines()
        return lines[-max_lines:]
    except OSError as e:
        return [f"无法读取日志: {e}"]


def get_query_param(name, default=""):
    qs = os.environ.get("QUERY_STRING", "")
    for part in qs.split("&"):
        if "=" in part:
            k, v = part.split("=", 1)
            if k == name:
                return v
    return default


def read_post_json():
    try:
        clen = int(os.environ.get("CONTENT_LENGTH", "0") or "0")
    except ValueError:
        clen = 0
    if clen <= 0 or clen > 262144:
        return {}
    raw = sys.stdin.buffer.read(clen)
    try:
        return json.loads(raw.decode("utf-8"))
    except Exception:
        return {}


def main():
    user = authenticate_admin()
    if not user:
        send_json({"ok": False, "error": "需要 DSM 管理员登录权限"}, "403 Forbidden")

    method = os.environ.get("REQUEST_METHOD", "GET").upper()
    action = get_query_param("action", "state")

    if method == "GET":
        if action == "state":
            is_poll = get_query_param("poll", "") == "1"
            send_json({
                "ok": True,
                "user": user,
                "config": load_config(),
                "daemon": read_daemon_status(check_auth=not is_poll),
            })
        elif action == "logs":
            try:
                lines = max(20, min(500, int(get_query_param("lines", "150"))))
            except ValueError:
                lines = 150
            send_json({"ok": True, "log_file": LOG_FILE, "lines": tail_log(lines)})
        else:
            send_json({"ok": False, "error": f"未知 action: {action}"}, "400 Bad Request")

    elif method == "POST":
        body = read_post_json()
        if action == "save":
            ok, result = save_config(body)
            if not ok:
                send_json({"ok": False, "error": result}, "400 Bad Request")
            # Try immediate SIGHUP reload; even if helper isn't ready, daemon watches mtime
            reloaded, reload_msg = run_ctl("reload")
            send_json({
                "ok": True,
                "config": result,
                "reloaded": reloaded,
                "message": "配置已保存并触发热重载" if reloaded else "配置已保存（守护进程将在数秒内自动检测生效）",
                "detail": reload_msg,
            })
        elif action == "reset":
            ok, result = save_config(DEFAULT_CONFIG)
            if not ok:
                send_json({"ok": False, "error": result}, "500 Internal Server Error")
            reloaded, _ = run_ctl("reload")
            send_json({
                "ok": True,
                "config": result,
                "reloaded": reloaded,
                "message": "已恢复默认参数并热重载",
            })
        elif action in ("start", "stop", "restart", "reload"):
            if action == "restart":
                run_ctl("stop")
                time.sleep(0.5)
                ok, msg = run_ctl("start")
            else:
                ok, msg = run_ctl(action)
            if not ok:
                send_json({"ok": False, "error": msg or f"执行 {action} 失败，请先完成一次性权限初始化"}, "500 Internal Server Error")
            time.sleep(0.6)
            send_json({"ok": True, "message": f"已执行 {action}", "daemon": read_daemon_status()})
        else:
            send_json({"ok": False, "error": f"未知 POST action: {action}"}, "400 Bad Request")
    else:
        send_json({"ok": False, "error": "Method not allowed"}, "405 Method Not Allowed")


if __name__ == "__main__":
    main()
