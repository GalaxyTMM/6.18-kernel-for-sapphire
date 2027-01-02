#!/bin/bash
# FirstKernel 6.18 for sapphire/sapphiren: full build + AnyKernel3 zip.
#
#   WS_ROOT          kernel_platform/ (default: two levels above this script)
#   VARIANT          sukisu (default) | noksu
#   STAGE            all (default) | gki | modules   (split for GitHub runners)
#   LTO_MODE         thin (default) | full | none
#   LOCALVERSION     default: the tree's (-FirstKernel)
#   SUKISU_REF       SukiSU-Ultra branch/tag/commit (default: main)
#   CLANG_BIN KBUILD_TOOLS_BIN MAKE43_BIN   toolchain (see .github/actions)
set -euo pipefail
WS_ROOT="${WS_ROOT:-$(cd "$(dirname "$0")/../.." && pwd)}"
CI_ROOT="$WS_ROOT/ci"; SAPP="$CI_ROOT/sapphire"
export WS_ROOT CI_ROOT
export VARIANT="${VARIANT:-sukisu}" STAGE="${STAGE:-all}" LTO_MODE="${LTO_MODE:-thin}"
export BUILD_JOBS="${BUILD_JOBS:-$(nproc)}"
export PATH="$CLANG_BIN:$KBUILD_TOOLS_BIN:$MAKE43_BIN:$PATH"
[ -n "${LOCALVERSION:-}" ] && export LOCALVERSION
COMMON=$WS_ROOT/common SOC=$WS_ROOT/soc OUT=$WS_ROOT/out-gki V=$WS_ROOT/vendor
J=$BUILD_JOBS

# ---- KernelSU source: SukiSU-Ultra (main, kprobes) or the tree's BakaSU stub for noksu
if [ "$VARIANT" = sukisu ]; then
  SK=$WS_ROOT/SukiSU-Ultra
  if [ ! -d "$SK/kernel" ]; then
    git clone -q https://github.com/SukiSU-Ultra/SukiSU-Ultra.git "$SK"
    git -C "$SK" checkout -q "${SUKISU_REF:-main}"
  fi
  echo "SukiSU-Ultra $(git -C "$SK" describe --tags --always) ($(git -C "$SK" log -1 --format=%h))"
  # This tree exports security_*_with_policy() (added for BakaSU's SELinux hiding);
  # SukiSU keeps static copies with the same names, so give its copies their own.
  if grep -q "security_context_to_sid_with_policy" "$COMMON/security/selinux/include/security.h"; then
    sed -i -E 's/\b(security_(context_to_sid|sid_to_context|compute_av_user)_with_policy)\b/ksu_\1/g' \
      "$SK/kernel/feature/selinux_hide.c"
  fi
  export BAKASU="$SK"
fi

# ---- GKI + soc + techpacks (the port's pipeline); its tapas zip is skipped
SKIP_TAPAS_PACKAGE=1 bash "$CI_ROOT/scripts/build_all_ci.sh"
[ "$STAGE" = gki ] && exit 0

PAYLOAD=$WS_ROOT/payload_mods LOGDIR=$WS_ROOT/logs TP=$WS_ROOT/qcom-modules/vendor/qcom/opensource
ASSETS=$CI_ROOT/assets
TP_UFLAGS=$(grep '^TP_UFLAGS=' "$CI_ROOT/scripts/build_all_ci.sh" | cut -d'"' -f2)
eval "$(grep '^MMINC=' "$CI_ROOT/scripts/build_all_ci.sh")"
EI=""; for i in $MMINC; do EI="$EI -I$i"; done
K="make -C $COMMON O=$OUT ARCH=arm64 LLVM=1 LLVM_IAS=1 -j$J KBUILD_BUILD_USER=root KBUILD_BUILD_HOST=sanketrohilla"
syms_except(){ local s r="$SOC/Module.symvers"; for s in "$LOGDIR"/*.symvers; do [ "$(basename "$s")" = "$1" ] || r="$r $s"; done; echo "$r"; }
step(){ echo "=== sapphire: $* ==="; }

step "sapphire-extra (charger, PD, touch, NFC, vibrator, SPI)"
X=$V/sapphire-extra
$K M=$X SOC=$SOC SX=$X KBUILD_EXTRA_SYMBOLS="$SOC/Module.symvers" \
  KCFLAGS="-Werror=incompatible-function-pointer-types" modules

step "sapphire-auth (battery auth)"
A=$V/sapphire-auth
$K M=$A SOC=$SOC SX=$A KBUILD_EXTRA_SYMBOLS="$SOC/Module.symvers $X/Module.symvers" \
  KCFLAGS="-Werror=incompatible-function-pointer-types -I$X/include -I$SOC/include -I$SOC/include/uapi -Wno-missing-prototypes -Wno-missing-declarations -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable -Wno-error -Wno-format -Wno-strict-prototypes -Wno-format-insufficient-args" \
  modules

step "sapphire-camera"
C=$V/sapphire-camera
$K M=$C modules KERNEL_SRC=$COMMON KERNEL_ROOT=$COMMON CONFIG_ARCH_KHAJE=y \
  KBUILD_EXTRA_SYMBOLS="$(syms_except camera.symvers)" \
  NOSTDINC_FLAGS="-nostdinc -I$SOC/include -I$SOC/include/uapi -I$TP/securemsm-kernel/include -I$TP/securemsm-kernel/include/linux" \
  KCFLAGS="-Wno-error -include $ASSETS/tp-autoconf.h $TP_UFLAGS -DCONFIG_ARCH_KHAJE=1 -DCONFIG_ARCH_BENGAL=1" \
  CAMERA_KERNEL_ROOT=$C MODNAME=camera CONFIG_ARCH_BENGAL=y

step "sapphire-audio"
AU=$V/sapphire-audio
$K M=$AU modules KERNEL_SRC=$COMMON KERNEL_ROOT=$COMMON CONFIG_ARCH_KHAJE=y \
  KBUILD_EXTRA_SYMBOLS="$(syms_except audio.symvers)" \
  NOSTDINC_FLAGS="-nostdinc -I$SOC/include -I$SOC/include/uapi $EI" \
  KCFLAGS="-Wno-error -include $ASSETS/tp-autoconf.h $TP_UFLAGS -DCONFIG_ARCH_KHAJE=1" \
  AUDIO_ROOT=$AU MODNAME=audio_dlkm

step "sapphire-ipa (mobile data)"
I=$V/sapphire-ipa
$K M=$I IPA_ROOT=$I modules KERNEL_SRC=$COMMON KERNEL_ROOT=$COMMON CONFIG_ARCH_KHAJE=y \
  KBUILD_EXTRA_SYMBOLS="$(syms_except audio.symvers)" \
  NOSTDINC_FLAGS="-nostdinc -I$I/include -I$I/include/uapi -I$SOC/include -I$SOC/include/uapi $EI" \
  KCFLAGS="-Wno-error -include $ASSETS/tp-autoconf.h $TP_UFLAGS -DCONFIG_ARCH_KHAJE=1"

step "oplus-modules (Stage 2: sched_assist, zram_opt, dynamic_readahead, uxmem_opt, hybridswap_zram, horae_shell_temp)"
OM=$V/oplus-modules
$K M=$OM modules \
  KCFLAGS="-Werror=incompatible-function-pointer-types"

# sapphire modules win over the tapas ones of the same name
cp -f $X/*.ko $A/*.ko $C/camera.ko "$PAYLOAD/"
find $OM -name '*.ko' -exec cp -f {} "$PAYLOAD/" \;
find $AU $I -name '*.ko' -exec cp -f {} "$PAYLOAD/" \;
rm -f "$PAYLOAD/msm_poweroff.ko" "$PAYLOAD/qcom-dload-mode.ko" "$PAYLOAD/qcom_va_minidump.ko"
for k in "$PAYLOAD"/*.ko; do
  vm=$(modinfo -F vermagic "$k" 2>/dev/null || true)
  [ "${vm%% *}" = "$(cat $OUT/include/config/kernel.release)" ] || { echo "FAIL vermagic $k: $vm" >&2; exit 1; }
done

step "stage 1 (vendor_boot) + vendor_dlkm"
W=$WS_ROOT/out-sapphire; rm -rf "$W"; mkdir -p "$W"
AS=$W/assets; cp -a "$ASSETS" "$AS"
for l in "$AS/stage1_modules.load" "$AS/stage1_modules.load.recovery"; do
  grep -vxE "onewire_gpio.ko|batt-ds28e16.ko|qcom-dload-mode.ko|qcom_va_minidump.ko" "$l" > "$l.t"; mv "$l.t" "$l"
  for bm in $(cat "$SAPP/vendor_dlkm.blocklist"); do
    grep -vxF "${bm}.ko" "$l" > "$l.t"; mv "$l.t" "$l"
    grep -vxF "${bm//-/_}.ko" "$l" > "$l.t"; mv "$l.t" "$l"
  done
done
# Ensure sapphire-native reboot reason, touch, and charge-pump modules are present in recovery
for sm in sapphire_reboot_reason.ko sc8541_charger.ko bq25960_charger.ko xiaomi_touch_game.ko lct_tp.ko focaltech_ts_i2c.ko; do
  grep -qxF "$sm" "$AS/stage1_modules.load.recovery" || echo "$sm" >> "$AS/stage1_modules.load.recovery"
done
for om in oplus_bsp_sched_assist.ko oplus_bsp_zram_opt.ko oplus_bsp_dynamic_readahead.ko oplus_bsp_uxmem_opt.ko oplus_bsp_hybridswap_zram.ko horae_shell_temp.ko mi_thermal_interface.ko; do
  grep -qxF "$om" "$AS/stage1_modules.load" || echo "$om" >> "$AS/stage1_modules.load"
done
rm -rf "$AS/vendor_dlkm_etc"; cp -a "$SAPP/vendor_dlkm_etc" "$AS/vendor_dlkm_etc"
grep -h "^blocklist" "$SAPP/device_vendor_dlkm.blocklist" >> "$AS/modules.blocklist" || true
for m in $(cat "$SAPP/vendor_dlkm.blocklist"); do echo "blocklist $m" >> "$AS/modules.blocklist"; done
COMMONARGS=(--kout "$OUT" --soc "$SOC" --payload "$PAYLOAD" --tpmods "$WS_ROOT/tpmods"
  --qcom-mods "$WS_ROOT/qcom-modules" --vendor-dir "$V" --assets "$AS"
  --strip "$(command -v llvm-strip)" --check-modules "$CI_ROOT/scripts/check_modules.py")
python3 "$CI_ROOT/scripts/build_stage1_ci.py" "${COMMONARGS[@]}" --out-tar "$W/stage1_modules.tar.gz"
python3 "$CI_ROOT/scripts/build_vendor_dlkm_ci.py" "${COMMONARGS[@]}" \
  --mkfs-erofs "$(command -v mkfs.erofs)" --fsck-erofs "$(command -v fsck.erofs)" \
  --out-img "$W/vendor_dlkm.img"

step "AnyKernel3 zip"
KREL=$(cat "$OUT/include/config/kernel.release")
case "$VARIANT" in sukisu) VL="SukiSU-Ultra" ;; *) VL="NoKSU" ;; esac
AK=$W/ak3; cp -a "$CI_ROOT/ak3_template" "$AK"; rm -rf "$AK/boot-files" "$AK/banner"
cp -f "$SAPP/anykernel.sh" "$AK/anykernel.sh"
sed -i "s|^kernel\.string=.*|kernel.string=${KREL} (${VL}) for sapphire|" "$AK/anykernel.sh"
cp -f "$OUT/arch/arm64/boot/Image" "$W/stage1_modules.tar.gz" "$W/vendor_dlkm.img" "$AK/"
printf '%s\n' "========================================" "  ${KREL}" "  ${VL} - Redmi Note 13 4G (sapphire/sapphiren)" "========================================" > "$AK/banner"
OUTD=$WS_ROOT/out-release; mkdir -p "$OUTD"
# Also export standalone Oplus/thermal/zram .ko bundle for inspection/manual vendor_boot patching
OM_BUNDLE="$OUTD/oplus-stage2-modules.tar.gz"
OM_TMP="$W/oplus_bundle"; rm -rf "$OM_TMP"; mkdir -p "$OM_TMP"
S1_CHK="$W/s1_check"; rm -rf "$S1_CHK"; mkdir -p "$S1_CHK"
tar -xzf "$W/stage1_modules.tar.gz" -C "$S1_CHK"
echo "=== Automated Stage 1 vendor_boot Module Verification ==="
for req_ko in oplus_bsp_sched_assist.ko oplus_bsp_zram_opt.ko oplus_bsp_uxmem_opt.ko oplus_bsp_dynamic_readahead.ko oplus_bsp_hybridswap_zram.ko horae_shell_temp.ko mi_thermal_interface.ko zram.ko zsmalloc.ko; do
  [ -f "$S1_CHK/$req_ko" ] || { echo "ERROR: missing $req_ko in stage1_modules.tar.gz!" >&2; exit 1; }
  vm=$(modinfo -F vermagic "$S1_CHK/$req_ko" 2>/dev/null || true)
  [ "${vm%% *}" = "$KREL" ] || { echo "ERROR: vermagic mismatch in $req_ko: $vm (expected $KREL)" >&2; exit 1; }
  cp -f "$S1_CHK/$req_ko" "$OM_TMP/"
  echo "OK stage1 module: $req_ko ($vm)"
done
for meta in modules.load modules.dep modules.alias modules.softdep; do
  [ -f "$S1_CHK/$meta" ] || { echo "ERROR: missing $meta in stage1_modules.tar.gz!" >&2; exit 1; }
  echo "OK metadata: $meta"
done
printf '%s\n' zsmalloc.ko zram.ko oplus_bsp_sched_assist.ko oplus_bsp_zram_opt.ko oplus_bsp_uxmem_opt.ko oplus_bsp_dynamic_readahead.ko oplus_bsp_hybridswap_zram.ko horae_shell_temp.ko mi_thermal_interface.ko > "$OM_TMP/modules.load"
tar -czf "$OM_BUNDLE" -C "$OM_TMP" .
echo "=== Anti-EDL Safety Gate (full stage) ==="
python3 "$CI_ROOT/scripts/anti_edl_gate.py" \
  --ws-root "$WS_ROOT" \
  --config "$OUT/.config" \
  --image "$OUT/arch/arm64/boot/Image" \
  --stage1-tar "$W/stage1_modules.tar.gz" \
  --vdlkm-img "$W/vendor_dlkm.img"
case "$VARIANT" in
  sukisu) ZIP="Galaxy's-6.18-kernel-SukiSu.zip" ;;
  *)      ZIP="Galaxy's-6.18-kernel-${VL}.zip" ;;
esac
rm -f "$OUTD/$ZIP"; (cd "$AK" && zip -qr9 "$OUTD/$ZIP" . -x '*.git*')
(cd "$OUTD" && sha256sum "$ZIP" | tee -a SHA256SUMS)
echo "=== DONE: $OUTD/$ZIP ==="
