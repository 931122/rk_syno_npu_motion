#!/bin/sh
# Install or uninstall ss_mpp_motiond as a systemd drop-in hook on Synology DSM.
# Usage (run on DSM as root):
#   sudo ./install.sh install   [bin_dir]
#   sudo ./install.sh uninstall

set -eu

PREFIX="/usr/local/ss_mpp_motiond"
DROPIN_DIR="/etc/systemd/system/pkgctl-SurveillanceStation.service.d"
DROPIN_FILE="$DROPIN_DIR/ss-mpp-motiond.conf"
SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"

usage() {
	echo "Usage: $0 {install|uninstall}" >&2
	exit 2
}

[ $# -ge 1 ] || usage

case "$1" in
install)
	if [ ! -x "$SCRIPT_DIR/ss_mpp_motiond" ]; then
		echo "Error: $SCRIPT_DIR/ss_mpp_motiond not found or not executable." >&2
		echo "Build it first with 'make' or place the compiled aarch64 binary here." >&2
		exit 1
	fi

	mkdir -p "$PREFIX/lib" "$PREFIX/models" "$DROPIN_DIR"
	install -m 0755 "$SCRIPT_DIR/ss_mpp_motiond" "$PREFIX/ss_mpp_motiond"
	install -m 0644 "$SCRIPT_DIR/systemd/ss-mpp-motiond.conf" "$DROPIN_FILE"

	if [ -d "$SCRIPT_DIR/lib" ]; then
		cp -a "$SCRIPT_DIR/lib/"*.so* "$PREFIX/lib/" 2>/dev/null || true
	fi
	if [ -d "$SCRIPT_DIR/models" ]; then
		cp -a "$SCRIPT_DIR/models/"*.rknn "$PREFIX/models/" 2>/dev/null || true
	fi

	systemctl daemon-reload
	echo "Installed to $PREFIX and hooked into pkgctl-SurveillanceStation.service."
	echo "Ensure $PREFIX/lib/librockchip_mpp.so*, $PREFIX/lib/librknnrt.so, and"
	echo "$PREFIX/models/yolov5s-640-640.rknn exist, then run:"
	echo "  sudo systemctl restart pkgctl-SurveillanceStation.service"
	;;
uninstall)
	if [ -f /run/ss_mpp_motiond.pid ]; then
		kill -TERM "$(cat /run/ss_mpp_motiond.pid)" 2>/dev/null || true
		rm -f /run/ss_mpp_motiond.pid
	fi
	rm -f "$DROPIN_FILE"
	rmdir "$DROPIN_DIR" 2>/dev/null || true
	systemctl daemon-reload
	echo "Removed drop-in hook. Binary/models remain in $PREFIX (remove manually if desired)."
	;;
*)
	usage
	;;
esac
