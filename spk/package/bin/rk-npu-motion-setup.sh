#!/bin/sh
# One-time minimal privilege setup for RKNPUMotion SPK on DSM 7.x.
# Installs the fixed-argument wrapper /usr/local/libexec/rk-npu-motion-ctl
# and a strict /etc/sudoers.d/rk-npu-motion rule.

set -eu

if [ "$(id -u)" -ne 0 ]; then
	echo "Please run as root: sudo sh $0" >&2
	exit 1
fi

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
CTL_SRC="${SCRIPT_DIR}/rk-npu-motion-ctl"
CTL_DST="/usr/local/libexec/rk-npu-motion-ctl"
SUDOERS_DST="/etc/sudoers.d/rk-npu-motion"

[ -f "$CTL_SRC" ] || { echo "Missing $CTL_SRC" >&2; exit 1; }

mkdir -p /usr/local/libexec /etc/sudoers.d
install -m 0755 -o root -g root "$CTL_SRC" "$CTL_DST"

cat > "${SUDOERS_DST}.tmp" <<'EOF'
# Minimal sudoers policy for RKNPUMotion SPK (fixed-argument commands only)
Defaults!/usr/local/libexec/rk-npu-motion-ctl !requiretty, !syslog, !pam_session
RKNPUMotion ALL=(root) NOPASSWD: /usr/local/libexec/rk-npu-motion-ctl start, /usr/local/libexec/rk-npu-motion-ctl stop, /usr/local/libexec/rk-npu-motion-ctl reload, /usr/local/libexec/rk-npu-motion-ctl status, /usr/local/libexec/rk-npu-motion-ctl check
system ALL=(root) NOPASSWD: /usr/local/libexec/rk-npu-motion-ctl start, /usr/local/libexec/rk-npu-motion-ctl stop, /usr/local/libexec/rk-npu-motion-ctl reload, /usr/local/libexec/rk-npu-motion-ctl status, /usr/local/libexec/rk-npu-motion-ctl check
http ALL=(root) NOPASSWD: /usr/local/libexec/rk-npu-motion-ctl start, /usr/local/libexec/rk-npu-motion-ctl stop, /usr/local/libexec/rk-npu-motion-ctl reload, /usr/local/libexec/rk-npu-motion-ctl status, /usr/local/libexec/rk-npu-motion-ctl check
EOF
chown root:root "${SUDOERS_DST}.tmp"
chmod 0440 "${SUDOERS_DST}.tmp"

if command -v visudo >/dev/null 2>&1; then
	visudo -cf "${SUDOERS_DST}.tmp" >/dev/null || { rm -f "${SUDOERS_DST}.tmp"; echo "sudoers validation failed" >&2; exit 1; }
fi
mv -f "${SUDOERS_DST}.tmp" "$SUDOERS_DST"

# Remove pending-auth marker and start service immediately
rm -f /var/packages/RKNPUMotion/var/.pending_auth
"$CTL_DST" start

echo "[RKNPUMotion] Authorization complete and service started."
