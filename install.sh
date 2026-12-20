#!/bin/sh
# One-click installer / uninstaller for rk_syno_npu_motion (ss_mpp_motiond) on Synology DSM.
#
# Online install (latest GitHub release):
#   curl -fsSL https://raw.githubusercontent.com/931122/rk_syno_npu_motion/main/install.sh | sudo sh
#
# Online install with mirror proxy or pinned version:
#   curl -fsSL https://raw.githubusercontent.com/931122/rk_syno_npu_motion/main/install.sh | sudo GH_PROXY=https://ghfast.top/ sh
#   curl -fsSL https://raw.githubusercontent.com/931122/rk_syno_npu_motion/main/install.sh | sudo VERSION=v1.0.0 sh
#
# Uninstall:
#   curl -fsSL https://raw.githubusercontent.com/931122/rk_syno_npu_motion/main/install.sh | sudo sh -s -- uninstall
#   curl -fsSL https://raw.githubusercontent.com/931122/rk_syno_npu_motion/main/install.sh | sudo sh -s -- uninstall --purge

set -eu

REPO="${REPO:-931122/rk_syno_npu_motion}"
VERSION="${VERSION:-latest}"
GH_PROXY="${GH_PROXY:-}"
ASSET_NAME="rk_syno_npu_motion-aarch64.tar.gz"
PREFIX="/usr/local/ss_mpp_motiond"
DROPIN_DIR="/etc/systemd/system/pkgctl-SurveillanceStation.service.d"
DROPIN_FILE="$DROPIN_DIR/ss-mpp-motiond.conf"
SERVICE_UNIT="pkgctl-SurveillanceStation.service"

ACTION="install"
NO_RESTART=0
PURGE=0
TMP_DIR=""

cleanup() {
	if [ -n "$TMP_DIR" ] && [ -d "$TMP_DIR" ]; then
		rm -rf "$TMP_DIR"
	fi
}
trap cleanup EXIT INT TERM

log() {
	printf '[rk_syno_npu_motion] %s\n' "$*"
}

die() {
	printf '[rk_syno_npu_motion] ERROR: %s\n' "$*" >&2
	exit 1
}

usage() {
	cat >&2 <<EOF
Usage: $0 [install|uninstall] [--no-restart] [--purge]

Environment variables:
  VERSION    Release tag to install (default: latest, e.g. v1.0.0)
  GH_PROXY   Optional GitHub download proxy prefix (e.g. https://ghfast.top/)
  REPO       GitHub repository (default: 931122/rk_syno_npu_motion)
EOF
	exit 2
}

while [ $# -gt 0 ]; do
	case "$1" in
	install|uninstall)
		ACTION="$1"
		;;
	--no-restart)
		NO_RESTART=1
		;;
	--purge)
		PURGE=1
		;;
	-h|--help)
		usage
		;;
	*)
		usage
		;;
	esac
	shift
done

need_root() {
	if [ "$(id -u)" -ne 0 ]; then
		die "Please run as root (e.g. pipe into 'sudo sh')."
	fi
}

stop_running_daemon() {
	if [ -f /run/ss_mpp_motiond.pid ]; then
		pid="$(cat /run/ss_mpp_motiond.pid 2>/dev/null || true)"
		if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
			log "Stopping running ss_mpp_motiond (pid=$pid)..."
			kill -TERM "$pid" 2>/dev/null || true
			i=0
			while [ "$i" -lt 25 ] && kill -0 "$pid" 2>/dev/null; do
				sleep 0.2
				i=$((i + 1))
			done
		fi
		rm -f /run/ss_mpp_motiond.pid
	fi
}

download_release() {
	arch="$(uname -m)"
	if [ "$arch" != "aarch64" ] && [ "$arch" != "arm64" ]; then
		die "Unsupported architecture: $arch (requires aarch64 Rockchip RK3566/RK3568)."
	fi

	if [ "$VERSION" = "latest" ]; then
		url="https://github.com/${REPO}/releases/latest/download/${ASSET_NAME}"
	else
		url="https://github.com/${REPO}/releases/download/${VERSION}/${ASSET_NAME}"
	fi

	if [ -n "$GH_PROXY" ]; then
		case "$GH_PROXY" in
		*/) url="${GH_PROXY}${url}" ;;
		*)  url="${GH_PROXY}/${url}" ;;
		esac
	fi

	TMP_DIR="$(mktemp -d /tmp/rk_syno_npu_motion.XXXXXX)"
	tarball="$TMP_DIR/$ASSET_NAME"

	log "Downloading $url ..."
	if command -v curl >/dev/null 2>&1; then
		curl -fL --retry 3 --connect-timeout 15 -o "$tarball" "$url" \
			|| die "Download failed. Try setting GH_PROXY if GitHub is unreachable."
	elif command -v wget >/dev/null 2>&1; then
		wget -O "$tarball" "$url" \
			|| die "Download failed. Try setting GH_PROXY if GitHub is unreachable."
	else
		die "Neither curl nor wget is installed."
	fi

	tar -xzf "$tarball" -C "$TMP_DIR" || die "Failed to extract $tarball"

	if [ -x "$TMP_DIR/ss_mpp_motiond" ]; then
		SRC_DIR="$TMP_DIR"
	else
		SRC_DIR="$(find "$TMP_DIR" -maxdepth 2 -name ss_mpp_motiond -type f -exec dirname {} \; | head -n 1)"
	fi
	[ -n "${SRC_DIR:-}" ] && [ -f "$SRC_DIR/ss_mpp_motiond" ] \
		|| die "Extracted archive does not contain ss_mpp_motiond."
}

do_install() {
	need_root

	SCRIPT_DIR=""
	if [ -n "${0:-}" ] && [ -f "$0" ]; then
		SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
	fi

	if [ -n "$SCRIPT_DIR" ] && [ -f "$SCRIPT_DIR/ss_mpp_motiond" ] && [ -f "$SCRIPT_DIR/systemd/ss-mpp-motiond.conf" ]; then
		SRC_DIR="$SCRIPT_DIR"
		log "Installing from local directory: $SRC_DIR"
	else
		download_release
	fi

	stop_running_daemon

	mkdir -p "$PREFIX/lib" "$PREFIX/models" "$DROPIN_DIR"
	install -m 0755 "$SRC_DIR/ss_mpp_motiond" "$PREFIX/ss_mpp_motiond"
	install -m 0644 "$SRC_DIR/systemd/ss-mpp-motiond.conf" "$DROPIN_FILE"

	if [ -d "$SRC_DIR/lib" ]; then
		cp -a "$SRC_DIR/lib/"*.so* "$PREFIX/lib/" 2>/dev/null || true
	fi
	if [ -d "$SRC_DIR/models" ]; then
		cp -a "$SRC_DIR/models/"*.rknn "$PREFIX/models/" 2>/dev/null || true
	fi

	# Clean up legacy standalone service if present
	if [ -f /etc/systemd/system/ss-mpp-motiond.service ]; then
		systemctl stop ss-mpp-motiond.service 2>/dev/null || true
		systemctl disable ss-mpp-motiond.service 2>/dev/null || true
		rm -f /etc/systemd/system/ss-mpp-motiond.service
	fi

	systemctl daemon-reload
	log "Installed binary, runtime libs, RKNN model, and systemd drop-in hook."

	if [ "$NO_RESTART" -eq 0 ] && systemctl is-active --quiet "$SERVICE_UNIT" 2>/dev/null; then
		log "Restarting $SERVICE_UNIT to activate hook..."
		systemctl restart "$SERVICE_UNIT"
		sleep 2
		if [ -f /run/ss_mpp_motiond.pid ]; then
			log "Running! supervisor pid=$(cat /run/ss_mpp_motiond.pid)"
		else
			log "Service restarted. Check /var/log/surveillance/ss_mpp_motiond.log for status."
		fi
	else
		log "Done. Start or restart Surveillance Station to activate:"
		log "  sudo systemctl restart $SERVICE_UNIT"
	fi

	log "Useful commands:"
	log "  sudo $PREFIX/ss_mpp_motiond --list-groups"
	log "  tail -f /var/log/surveillance/ss_mpp_motiond.log"
}

do_uninstall() {
	need_root
	stop_running_daemon
	rm -f "$DROPIN_FILE"
	rmdir "$DROPIN_DIR" 2>/dev/null || true
	systemctl daemon-reload

	if [ "$PURGE" -eq 1 ]; then
		rm -rf "$PREFIX" /var/log/surveillance/ss_mpp_motiond.log /var/tmp/ss_mpp_motiond.*.pending
		log "Uninstalled hook and purged $PREFIX."
	else
		log "Removed systemd drop-in hook (files in $PREFIX kept; pass --purge to remove)."
	fi
}

case "$ACTION" in
install)   do_install ;;
uninstall) do_uninstall ;;
esac
