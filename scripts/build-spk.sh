#!/bin/sh
set -eu

SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
REPO_DIR="$(CDPATH= cd -- "${SCRIPT_DIR}/.." && pwd)"

TOOLCHAIN_DEFAULT="/home/yxl/my_proj/syno/tools/prebuilts/gcc/linux-x86/aarch64/gcc-arm-10.3-2021.07-x86_64-aarch64-none-linux-gnu/bin/aarch64-none-linux-gnu-"
CROSS_COMPILE="${CROSS_COMPILE:-$TOOLCHAIN_DEFAULT}"
MPP_PREFIX="${MPP_PREFIX:-${REPO_DIR}/../syno/build/ffmpeg-spk-work/stage/usr}"
RKNN_INC="${RKNN_INC:-${REPO_DIR}/../syno/build/rknn-sdk/include}"
RKNN_LIB="${RKNN_LIB:-${REPO_DIR}/../syno/build/rknn-sdk/lib/librknnrt.so}"
RKNN_MODEL="${RKNN_MODEL:-${REPO_DIR}/../syno/build/rknn-sdk/model/yolov5s-640-640.rknn}"

SPK_SRC="${REPO_DIR}/spk"
VERSION="$(sed -n 's/^version="\([^"]*\)"/\1/p' "${SPK_SRC}/INFO")"
PKG_NAME="$(sed -n 's/^package="\([^"]*\)"/\1/p' "${SPK_SRC}/INFO")"
OUT_DIR="${OUT_DIR:-${REPO_DIR}/dist}"
STAGE_DIR="${OUT_DIR}/spk-stage"
OUT_SPK="${OUT_DIR}/${PKG_NAME}-aarch64-${VERSION}.spk"

echo "[build-spk] Building ss_mpp_motiond..."
make -C "$REPO_DIR" clean
make -C "$REPO_DIR" CROSS_COMPILE="$CROSS_COMPILE" MPP_PREFIX="$MPP_PREFIX" RKNN_INC="$RKNN_INC"

[ -f "$RKNN_LIB" ] || { echo "Missing RKNN_LIB: $RKNN_LIB" >&2; exit 1; }
[ -f "$RKNN_MODEL" ] || { echo "Missing RKNN_MODEL: $RKNN_MODEL" >&2; exit 1; }

rm -rf "$STAGE_DIR"
mkdir -p "${STAGE_DIR}/target/bin" "${STAGE_DIR}/target/lib" "${STAGE_DIR}/target/models" "${STAGE_DIR}/target/etc" "${STAGE_DIR}/spk"

# Assemble package.tgz contents
cp -a "${SPK_SRC}/package/." "${STAGE_DIR}/target/"
sed -i "s/__SPK_VERSION__/${VERSION}/g" \
	"${STAGE_DIR}/target/ui/index.html" \
	"${STAGE_DIR}/target/ui/dsm_app.js"
install -m 0755 "${REPO_DIR}/ss_mpp_motiond" "${STAGE_DIR}/target/bin/ss_mpp_motiond"
"${CROSS_COMPILE}strip" "${STAGE_DIR}/target/bin/ss_mpp_motiond" 2>/dev/null || true
install -m 0755 "${REPO_DIR}/rknpu_api_cgi" "${STAGE_DIR}/target/ui/api.cgi"
"${CROSS_COMPILE}strip" "${STAGE_DIR}/target/ui/api.cgi" 2>/dev/null || true
chmod 0755 "${STAGE_DIR}/target/bin/rk-npu-motion-ctl" "${STAGE_DIR}/target/bin/rk-npu-motion-setup.sh" "${STAGE_DIR}/target/ui/api.cgi"

# Pre-compress static UI assets so nginx gzip_static serves them with zero CPU overhead
for f in "${STAGE_DIR}/target/ui/"*.html "${STAGE_DIR}/target/ui/"*.js "${STAGE_DIR}/target/ui/"*.css; do
	[ -f "$f" ] || continue
	gzip -9 -k -f "$f"
done

cp -a "${MPP_PREFIX}/lib/librockchip_mpp.so"* "${STAGE_DIR}/target/lib/"
cp -a "$RKNN_LIB" "${STAGE_DIR}/target/lib/"
cp -a "$RKNN_MODEL" "${STAGE_DIR}/target/models/"

tar -C "${STAGE_DIR}/target" --owner=0 --group=0 -czf "${STAGE_DIR}/spk/package.tgz" .

# Assemble outer SPK archive
cp -a "${SPK_SRC}/INFO" "${SPK_SRC}/PACKAGE_ICON.PNG" "${SPK_SRC}/PACKAGE_ICON_256.PNG" "${STAGE_DIR}/spk/"
cp -a "${SPK_SRC}/conf" "${SPK_SRC}/scripts" "${STAGE_DIR}/spk/"
chmod 0755 "${STAGE_DIR}/spk/scripts/"*

# Record exact extracted size in INFO (in KB)
EXTRACT_KB="$(du -sk "${STAGE_DIR}/target" | awk '{print $1}')"
if grep -q '^extractsize=' "${STAGE_DIR}/spk/INFO"; then
	sed -i "s/^extractsize=.*/extractsize=\"${EXTRACT_KB}\"/" "${STAGE_DIR}/spk/INFO"
else
	printf 'extractsize="%s"\n' "$EXTRACT_KB" >> "${STAGE_DIR}/spk/INFO"
fi

mkdir -p "$OUT_DIR"
rm -f "$OUT_SPK"
tar -C "${STAGE_DIR}/spk" --owner=0 --group=0 -cf "$OUT_SPK" \
	INFO PACKAGE_ICON.PNG PACKAGE_ICON_256.PNG conf scripts package.tgz

rm -rf "$STAGE_DIR"
ls -lh "$OUT_SPK"
echo "[build-spk] Output: $OUT_SPK"
