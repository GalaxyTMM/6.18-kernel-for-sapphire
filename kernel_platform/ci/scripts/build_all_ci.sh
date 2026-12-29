#!/usr/bin/env bash
set -euo pipefail

# Expected environment inputs (overridable):
#   WS_ROOT          Root containing common/, soc/, qcom-modules/, vendor/, BakaSU/, ci/
#   CI_ROOT          Path to ci/ (scripts/, assets/, ak3_template/, docs/)
#   VARIANT          "bakasu" (default) or "noksu"
#   LTO_MODE         "full" (default), "thin", or "none"
#   LOCALVERSION     e.g. "-tapas-v1.0"
#   CLANG_BIN        Path to clang-r584948c/bin
#   KBUILD_TOOLS_BIN Path to linux_musl-x86/bin (pahole v1.27, mkfs.erofs 1.8.3, fsck.erofs, avbtool)
#   MAKE43_BIN       Path to GNU Make 4.3 bin dir

WS_ROOT="${WS_ROOT:-$PWD}"
CI_ROOT="${CI_ROOT:-$WS_ROOT/ci}"
COMMON="${COMMON:-$WS_ROOT/common}"
OUT="${OUT:-$WS_ROOT/out-gki}"
SOC="${SOC:-$WS_ROOT/soc}"
TP="${TP:-$WS_ROOT/qcom-modules/vendor/qcom/opensource}"
VENDOR="${VENDOR:-$WS_ROOT/vendor}"
BAKASU="${BAKASU:-$WS_ROOT/BakaSU}"
ASSETS="${ASSETS:-$CI_ROOT/assets}"
SCRIPTS="${SCRIPTS:-$CI_ROOT/scripts}"
AK3_TPL="${AK3_TPL:-$CI_ROOT/ak3_template}"
OUT_DIR="${OUT_DIR:-$WS_ROOT/out-release}"

VARIANT="${VARIANT:-bakasu}"
LTO_MODE="${LTO_MODE:-full}"
if [ -z "${LOCALVERSION+x}" ] || [ -z "$LOCALVERSION" ]; then
  LOCALVERSION="-android17-6.18-2026-12_r4"
fi
STAGE="${STAGE:-all}"
KV="$(awk '/^VERSION =/{v=$3} /^PATCHLEVEL =/{p=$3} /^SUBLEVEL =/{s=$3} END{print v"."p"."s}' "$COMMON/Makefile")"
if [ "$LOCALVERSION" = "-android17-8-gauto" ] || [ "$LOCALVERSION" = "-android17-8" ]; then
  GSHA="$(git -C "$WS_ROOT" rev-parse --short=12 HEAD 2>/dev/null || echo '000000000000')"
  LOCALVERSION="-android17-8-g${GSHA}"
fi
JOBS="${JOBS:-$(nproc)}"
# Leave 1 CPU core & runner CPU/IO priority free so Runner.Worker stays responsive under Full LTO
BUILD_JOBS="${BUILD_JOBS:-$(( JOBS > 2 ? JOBS - 1 : JOBS ))}"

run_nice() {
  if [ "${NO_NICE:-0}" = 1 ]; then "$@"; return; fi
  if command -v ionice >/dev/null 2>&1; then
    nice -n 10 ionice -c 2 -n 7 "$@"
  else
    nice -n 10 "$@"
  fi
}

# Auto-detect fetched prebuilts when invoked standalone if env vars are unset
for _base in "$WS_ROOT/.." "$PWD"; do
  if [ -z "${CLANG_BIN:-}" ] && [ -x "$_base/prebuilts/clang-repo/clang-r584948c/bin/clang" ]; then
    CLANG_BIN="$(cd "$_base/prebuilts/clang-repo/clang-r584948c/bin" && pwd)"
  fi
  if [ -z "${KBUILD_TOOLS_BIN:-}" ] && [ -x "$_base/prebuilts/kbt/linux_musl-x86/bin/pahole" ]; then
    KBUILD_TOOLS_BIN="$(cd "$_base/prebuilts/kbt/linux_musl-x86/bin" && pwd)"
  fi
  if [ -z "${MAKE43_BIN:-}" ] && [ -x "$_base/prebuilts/make43/bin/make" ]; then
    MAKE43_BIN="$(cd "$_base/prebuilts/make43/bin" && pwd)"
  fi
done

export PATH="${MAKE43_BIN:+$MAKE43_BIN:}${CLANG_BIN:+$CLANG_BIN:}${KBUILD_TOOLS_BIN:+$KBUILD_TOOLS_BIN:}$PATH"
echo "=== Toolchain Check ==="
which clang ld.lld make pahole mkfs.erofs
make --version | head -n 2
CLANG_VER_STR="$(clang --version | head -n 2)"
echo "$CLANG_VER_STR"
if echo "$CLANG_VER_STR" | grep -qi "Ubuntu clang" || ! echo "$CLANG_VER_STR" | grep -q "Android"; then
  echo "ERROR: Expected AOSP Android clang (r584948c), got: $CLANG_VER_STR" >&2
  exit 1
fi
command -v ld.lld >/dev/null 2>&1 || { echo "ERROR: ld.lld not found in PATH=$PATH" >&2; exit 1; }
REAL_LD_LLD="$(command -v ld.lld)"
WRAP_BIN="$WS_ROOT/.wrap_bin"
mkdir -p "$WRAP_BIN"
cat > "$WRAP_BIN/ld.lld" <<EOF
#!/usr/bin/env bash
exec "$REAL_LD_LLD" --threads="\${LLD_THREADS:-2}" "\$@"
EOF
chmod +x "$WRAP_BIN/ld.lld"
export PATH="$WRAP_BIN:$PATH"
echo "Wrapped ld.lld: $(command -v ld.lld) -> $REAL_LD_LLD (--threads=\${LLD_THREADS:-2})"
ld.lld --version | head -n 1
pahole --version

print_stats() {
  echo "--- Telemetry ($1) ---"
  free -h
  df -h / /mnt 2>/dev/null || df -h /
}

# Wire BakaSU Kconfig/source symlink (required by drivers/Kconfig even when CONFIG_KSU=n)
if [ -d "$BAKASU/kernel" ]; then
  ln -sfn "$(realpath --relative-to="$COMMON/drivers" "$BAKASU/kernel")" "$COMMON/drivers/kernelsu"
fi

# Clean workspace staging dirs
mkdir -p "$OUT" "$OUT_DIR"
PAYLOAD="$WS_ROOT/payload_mods"
TPMODS="$WS_ROOT/tpmods"
LOGDIR="$WS_ROOT/logs"
rm -rf "$PAYLOAD" "$TPMODS" "$LOGDIR"
mkdir -p "$PAYLOAD" "$TPMODS" "$LOGDIR"

case "$VARIANT" in
  bakasu) VAR_LABEL="BakaSU-SUSFS" ;;
  sukisu) VAR_LABEL="SukiSU-Ultra" ;;
  noksu)  VAR_LABEL="NoKSU" ;;
  *)
    echo "ERROR: Invalid VARIANT=$VARIANT (expected bakasu|sukisu|noksu)" >&2
    exit 1
    ;;
esac

case "$LTO_MODE" in
  full) LTO_SUFFIX="FullLTO" ;;
  thin) LTO_SUFFIX="ThinLTO" ;;
  none) LTO_SUFFIX="NoLTO" ;;
  *)
    echo "ERROR: Invalid LTO_MODE=$LTO_MODE (expected full|thin|none)" >&2
    exit 1
    ;;
esac

if [ "$STAGE" = "all" ] || [ "$STAGE" = "gki" ]; then
# Kernel version from the Makefile (ACK updates change it)
KV="$(awk '/^VERSION =/{v=$3} /^PATCHLEVEL =/{p=$3} /^SUBLEVEL =/{s=$3} END{print v"."p"."s}' "$COMMON/Makefile")"
echo "=== Phase 1: Configure GKI ${KV} (VARIANT=$VARIANT, LTO=$LTO_MODE, LOCALVERSION=$LOCALVERSION) ==="
cp -f "$ASSETS/gki_618.config" "$OUT/.config"
"$COMMON/scripts/config" --file "$OUT/.config" \
  --set-str LOCALVERSION "$LOCALVERSION" \
  --disable LOCALVERSION_AUTO \
  --enable CC_OPTIMIZE_FOR_PERFORMANCE \
  --disable CC_OPTIMIZE_FOR_SIZE \
  --enable BBG \
  --disable BBG_BLOCK_BOOT \
  --disable BBG_BLOCK_RECOVERY \
  --set-str LSM "landlock,lockdown,yama,loadpin,safesetid,selinux,smack,tomoyo,apparmor,ipe,bpf,baseband_guard" \
  --enable TCP_CONG_BBR \
  --enable DEFAULT_BBR \
  --set-str DEFAULT_TCP_CONG "bbr" \
  --enable NET_SCH_FQ \
  --enable NET_SCH_CAKE \
  --enable NET_SCH_PIE \
  --enable NET_SCH_FQ_PIE \
  --enable NET_SCH_DEFAULT \
  --enable DEFAULT_FQ \
  --set-str DEFAULT_NET_SCH "fq" \
  --enable MEMCG \
  --enable MEMCG_V1 \
  --enable TMPFS_POSIX_ACL \
  --enable LRU_GEN \
  --enable LRU_GEN_ENABLED \
  --enable SM6225_MM_CUSHION \
  --enable MQ_IOSCHED_SM6225 \
  --enable MQ_IOSCHED_DEFAULT_SM6225 \
  --enable CHR_DEV_SG \
  --enable WQ_POWER_EFFICIENT_DEFAULT \
  --disable RCU_LAZY_DEFAULT_OFF \
  --enable NTSYNC \
  --enable IP_SET \
  --enable IP_SET_HASH_IP \
  --enable IP_SET_HASH_NET \
  --enable IP_SET_HASH_MAC \
  --enable NETFILTER_XT_SET \
  --enable IP6_NF_NAT \
  --enable IP6_NF_TARGET_MASQUERADE \
  --enable IP_NF_TARGET_TTL \
  --enable IP6_NF_TARGET_HL \
  --enable NETFILTER_XT_TARGET_HL

case "$VARIANT" in
  bakasu|sukisu)
    "$COMMON/scripts/config" --file "$OUT/.config" \
      --enable KSU \
      --disable KSU_TRACEPOINT_HOOK \
      --disable KSU_MANUAL_HOOK \
      --enable KSU_SUSFS \
      --enable KSU_SUSFS_SUS_PATH \
      --enable KSU_SUSFS_SUS_MOUNT \
      --enable KSU_SUSFS_SUS_KSTAT \
      --enable KSU_SUSFS_SPOOF_UNAME \
      --enable KSU_SUSFS_ENABLE_LOG \
      --enable KSU_SUSFS_HIDE_KSU_SUSFS_SYMBOLS \
      --enable KSU_SUSFS_SPOOF_CMDLINE_OR_BOOTCONFIG \
      --enable KSU_SUSFS_OPEN_REDIRECT \
      --enable KSU_SUSFS_SUS_MAP \
      --disable KSU_SUSFS_PRIORITY_UID_FILTER \
      --enable KSU_MULTI_MANAGER_SUPPORT
    [ "$VARIANT" = sukisu ] && VAR_LABEL="SukiSU-Ultra" || VAR_LABEL="BakaSU-SUSFS"
    ;;
  noksu)
    "$COMMON/scripts/config" --file "$OUT/.config" \
      --disable KSU \
      --disable KSU_TRACEPOINT_HOOK \
      --disable KSU_SUSFS \
      --disable KSU_MULTI_MANAGER_SUPPORT \
      --disable KSU_MANUAL_HOOK \
      --disable KSU_DEBUG
    VAR_LABEL="NoKSU"
    ;;
  *)
    echo "ERROR: Invalid VARIANT=$VARIANT (expected bakasu|noksu)" >&2
    exit 1
    ;;
esac

case "$LTO_MODE" in
  full)
    "$COMMON/scripts/config" --file "$OUT/.config" \
      --disable LTO_NONE --disable LTO_CLANG_THIN --enable LTO_CLANG_FULL
    LTO_SUFFIX="FullLTO"
    ;;
  thin)
    "$COMMON/scripts/config" --file "$OUT/.config" \
      --disable LTO_NONE --disable LTO_CLANG_FULL --enable LTO_CLANG_THIN
    LTO_SUFFIX="ThinLTO"
    ;;
  none)
    "$COMMON/scripts/config" --file "$OUT/.config" \
      --enable LTO_NONE --disable LTO_CLANG_THIN --disable LTO_CLANG_FULL
    LTO_SUFFIX="NoLTO"
    ;;
  *)
    echo "ERROR: Invalid LTO_MODE=$LTO_MODE (expected full|thin|none)" >&2
    exit 1
    ;;
esac

if [ -n "${EXTRA_CONFIG_ARGS:-}" ]; then "$COMMON/scripts/config" --file "$OUT/.config" $EXTRA_CONFIG_ARGS; fi

# Stage 1: Oplus BSP built-in modules (SM6225 / Linux 6.18)
# Note: OPLUS_CHG is explicitly disabled — sapphire uses native power_supply
# (pm7250b-smb5, pm7250b-qg, sc8541, xm_smart_chg, batt_verify) directly.
"$COMMON/scripts/config" --file "$OUT/.config" \
  --enable OPLUS_SYSTEM_KERNEL_QCOM \
  --enable OPLUS_BOOT \
  --enable OPLUS_FORCE_SHUTDOWN \
  --enable OPLUS_PROJECT \
  --enable OPLUS_DEVICE_INFO \
  --enable OPLUS_VNET \
  --enable OPLUS_HANS \
  --enable OPLUS_MEM_CORE \
  --enable OPLUS_PROCESS_RECLAIM \
  --enable OPLUS_PROACTIVE_COMPACT \
  --enable OPLUS_DUMP_TASKS_MEM \
  --enable OPLUS_SIGKILL_DIAGNOSIS \
  --enable OPLUS_KSWAPD_OPT \
  --enable OPLUS_FMONITOR \
  --enable OPLUS_FRAME_BOOST \
  --enable OPLUS_MIDAS \
  --enable OPLUS_HEALTHINFO \
  --enable OPLUS_LEVELPROTECT \
  --enable OPLUS_FG_UID \
  --enable OPLUS_STORAGE \
  --disable OPLUS_CHG \
  --enable OPLUS_AFS_CONFIG \
  --enable OPLUS_BINDER_STRATEGY \
  --enable OPLUS_CPU_UA_CTRL \
  --enable OPLUS_EXIT_MM_OPTIMIZE \
  --enable OPLUS_FREQQOS_MONITOR \
  --enable OPLUS_LOCKING_STRATEGY \
  --enable OPLUS_POWER_PROCS_LOAD \
  --enable OPLUS_QOS_SCHED \
  --enable OPLUS_TASK_CPUSTATS

# Stage 2/Recovery safety: ensure all ramdisk decompressors and core recovery options are enabled
"$COMMON/scripts/config" --file "$OUT/.config" \
  --enable BLK_DEV_INITRD \
  --enable RD_GZIP \
  --enable RD_BZIP2 \
  --enable RD_LZMA \
  --enable RD_XZ \
  --enable RD_LZO \
  --enable RD_LZ4 \
  --enable RD_ZSTD \
  --enable TMPFS \
  --enable TMPFS_XATTR \
  --enable TMPFS_POSIX_ACL \
  --enable EXT4_FS \
  --enable F2FS_FS \
  --enable EROFS_FS \
  --enable VFAT_FS \
  --enable EXFAT_FS \
  --enable FUSE_FS \
  --enable DM_CRYPT \
  --enable BLK_INLINE_ENCRYPTION \
  --enable USB_GADGET \
  --enable USB_CONFIGFS \
  --enable USB_CONFIGFS_F_FS \
  --enable USB_DWC3 \
  --enable USB_DWC3_QCOM \
  --enable SCSI_UFSHCD \
  --enable PSTORE \
  --enable PSTORE_RAM \
  --enable PSTORE_CONSOLE \
  --set-val PANIC_TIMEOUT 5

# Stage 3: Safe optimization & debug bloat removal (keeps KSU, SUSFS, BTF/BPF, KPROBES, PSTORE, SELINUX)
# Keep SLUB_DEBUG (with SLUB_DEBUG_ON=n), ARM64_MTE, and ARM64_SVE enabled so core struct layouts
# (kmem_cache, task_struct, mm_struct) and MODVERSIONS remain ABI-compatible with GKI 6.18 recovery modules.
"$COMMON/scripts/config" --file "$OUT/.config" \
  --disable KASAN \
  --disable KASAN_HW_TAGS \
  --disable KASAN_VMALLOC \
  --disable UBSAN \
  --disable KCSAN \
  --disable PROVE_LOCKING \
  --disable DEBUG_LOCK_ALLOC \
  --disable DEBUG_PREEMPT \
  --disable SCHED_DEBUG \
  --disable SCHEDSTATS \
  --disable FUNCTION_TRACER \
  --disable FTRACE_SYSCALLS \
  --enable SLUB_DEBUG \
  --disable SLUB_DEBUG_ON \
  --enable ARM64_MTE \
  --enable ARM64_SVE \
  --disable BLK_DEBUG_FS \
  --disable PM_DEBUG \
  --disable IOSCHED_BFQ \
  --enable STRIP_ASM_SYMS \
  --enable RELR \
  --enable PREEMPT \
  --enable HZ_250 \
  --enable LRU_GEN \
  --enable LRU_GEN_ENABLED \
  --module ZRAM \
  --module ZSMALLOC \
  --enable ZRAM_BACKEND_LZ4 \
  --enable ZRAM_BACKEND_ZSTD \
  --enable ZRAM_DEF_COMP_LZ4

make -C "$COMMON" O="$OUT" ARCH=arm64 LLVM=1 LLVM_IAS=1 LOCALVERSION= olddefconfig

echo "=== Config Audit (KSU / SUSFS / Oplus / Recovery / Optimization) ==="
grep -E "^#? ?CONFIG_(KSU([A-Z0-9_]*)|OPLUS_[A-Z0-9_]+|KASAN([A-Z0-9_]*)|SCHEDSTATS|ARM64_MTE|ARM64_SVE|BLK_DEBUG_FS|PM_DEBUG|SLUB_DEBUG(_ON)?|IOSCHED_BFQ|MQ_IOSCHED_(DEFAULT_)?SM6225|STRIP_ASM_SYMS|DEBUG_INFO_BTF|LTO_CLANG([A-Z0-9_]*)|LRU_GEN([A-Z0-9_]*)|TCP_CONG_BBR|DEFAULT_BBR|PREEMPT|HZ_250|RELR|ZRAM|ZSMALLOC|PSTORE([A-Z0-9_]*)|KPROBES|BPF_SYSCALL|OVERLAY_FS|TMPFS_XATTR|TMPFS_POSIX_ACL|SECURITY_SELINUX|BLK_DEV_INITRD|RD_(GZIP|BZIP2|LZMA|XZ|LZO|LZ4|ZSTD)|DM_CRYPT|BLK_INLINE_ENCRYPTION|USB_CONFIGFS(_F_FS)?|USB_DWC3(_QCOM)?|SCSI_UFSHCD|EXT4_FS|F2FS_FS|EROFS_FS|VFAT_FS|EXFAT_FS|FUSE_FS)=" "$OUT/.config" | sort || true
echo "=================================================================="

echo "=== Automated Config Verification ==="
MISSING_CFGS=""
REQUIRED_CFGS=(
  CONFIG_OPLUS_SYSTEM_KERNEL_QCOM
  CONFIG_OPLUS_BOOT
  CONFIG_OPLUS_FORCE_SHUTDOWN
  CONFIG_OPLUS_PROJECT
  CONFIG_OPLUS_DEVICE_INFO
  CONFIG_OPLUS_VNET
  CONFIG_OPLUS_HANS
  CONFIG_OPLUS_MEM_CORE
  CONFIG_OPLUS_PROCESS_RECLAIM
  CONFIG_OPLUS_PROACTIVE_COMPACT
  CONFIG_OPLUS_DUMP_TASKS_MEM
  CONFIG_OPLUS_SIGKILL_DIAGNOSIS
  CONFIG_OPLUS_KSWAPD_OPT
  CONFIG_OPLUS_FMONITOR
  CONFIG_OPLUS_FRAME_BOOST
  CONFIG_OPLUS_MIDAS
  CONFIG_OPLUS_HEALTHINFO
  CONFIG_OPLUS_LEVELPROTECT
  CONFIG_OPLUS_FG_UID
  CONFIG_OPLUS_STORAGE
  CONFIG_OPLUS_AFS_CONFIG
  CONFIG_OPLUS_BINDER_STRATEGY
  CONFIG_OPLUS_CPU_UA_CTRL
  CONFIG_OPLUS_EXIT_MM_OPTIMIZE
  CONFIG_OPLUS_FREQQOS_MONITOR
  CONFIG_OPLUS_LOCKING_STRATEGY
  CONFIG_OPLUS_POWER_PROCS_LOAD
  CONFIG_OPLUS_QOS_SCHED
  CONFIG_OPLUS_TASK_CPUSTATS
  CONFIG_PREEMPT
  CONFIG_LRU_GEN
  CONFIG_LRU_GEN_ENABLED
  CONFIG_TCP_CONG_BBR
  CONFIG_DEFAULT_BBR
  CONFIG_RELR
  CONFIG_BLK_DEV_INITRD
  CONFIG_RD_GZIP
  CONFIG_RD_BZIP2
  CONFIG_RD_LZMA
  CONFIG_RD_XZ
  CONFIG_RD_LZO
  CONFIG_RD_LZ4
  CONFIG_RD_ZSTD
  CONFIG_TMPFS
  CONFIG_TMPFS_XATTR
  CONFIG_TMPFS_POSIX_ACL
  CONFIG_EXT4_FS
  CONFIG_F2FS_FS
  CONFIG_EROFS_FS
  CONFIG_VFAT_FS
  CONFIG_EXFAT_FS
  CONFIG_FUSE_FS
  CONFIG_DM_CRYPT
  CONFIG_BLK_INLINE_ENCRYPTION
  CONFIG_CRYPTO_AES
  CONFIG_CRYPTO_XTS
  CONFIG_CRYPTO_SHA256
  CONFIG_CRYPTO_SHA512
  CONFIG_USB_GADGET
  CONFIG_USB_CONFIGFS
  CONFIG_USB_CONFIGFS_F_FS
  CONFIG_USB_DWC3
  CONFIG_USB_DWC3_QCOM
  CONFIG_SCSI_UFSHCD
  CONFIG_PSTORE
  CONFIG_PSTORE_RAM
  CONFIG_SECURITY_SELINUX
  CONFIG_BPF_SYSCALL
  CONFIG_SLUB_DEBUG
  CONFIG_ARM64_MTE
  CONFIG_ARM64_SVE
)
if [ "$VARIANT" = "bakasu" ] || [ "$VARIANT" = "sukisu" ]; then
  REQUIRED_CFGS+=(CONFIG_KSU)
fi
if [ "$VARIANT" = "bakasu" ]; then
  REQUIRED_CFGS+=(CONFIG_KSU_SUSFS)
fi
for sym in "${REQUIRED_CFGS[@]}"; do
  if ! grep -qx "${sym}=y" "$OUT/.config"; then
    echo "ERROR: required built-in config missing after olddefconfig: ${sym}=y" >&2
    MISSING_CFGS="$MISSING_CFGS $sym"
  fi
done
if [ -n "$MISSING_CFGS" ]; then
  echo "ABORT: missing configs:$MISSING_CFGS" >&2
  exit 1
fi
for msym in CONFIG_ZRAM CONFIG_ZSMALLOC; do
  if ! grep -qx "${msym}=m" "$OUT/.config"; then
    echo "ERROR: expected modular config ${msym}=m after olddefconfig!" >&2
    exit 1
  fi
done
echo "OK: all ${#REQUIRED_CFGS[@]} required Oplus/Recovery/KSU/Opt configs verified =y (+ ZRAM/ZSMALLOC =m)"

echo "=== Phase 2: Build GKI Image & in-tree modules ($VAR_LABEL / $LTO_SUFFIX, j=$BUILD_JOBS) ==="
print_stats "Phase 2 start"
echo "=== Phase 2a: Pre-check drivers/oplus/ (-k to surface all errors fast) ==="
run_nice make -C "$COMMON" O="$OUT" ARCH=arm64 LLVM=1 LLVM_IAS=1 LOCALVERSION= \
  KBUILD_BUILD_USER=root KBUILD_BUILD_HOST=sanketrohilla -j"$BUILD_JOBS" -k \
  drivers/oplus/
run_nice make -C "$COMMON" O="$OUT" ARCH=arm64 LLVM=1 LLVM_IAS=1 LOCALVERSION= \
  KBUILD_BUILD_USER=root KBUILD_BUILD_HOST=sanketrohilla -j"$BUILD_JOBS" \
  Image
print_stats "Phase 2 Image done"
echo "=== Automated System.map Verification (Oplus built-ins; oplus_chg disabled) ==="
for sym in register_devinfo register_device_proc get_project get_PCB_Version oplus_is_recovery_mode oplus_is_charger_mode oplus_bootarg_get_value fbg_get_boost_uclamp oplus_fbg_notify_scene oplus_fbg_set_sa_owns_uclamp oplus_sched_get_root_dir oplus_midas_report_scene oplus_is_fg_uid oplus_storage_proc_root oplus_mem_proc_root; do
  if grep -qE " [TtDdRr] ${sym}$" "$OUT/System.map"; then
    echo "OK symbol: $sym"
  else
    echo "ERROR: symbol $sym missing from System.map!" >&2
    exit 1
  fi
done
for init_sym in device_info_init oplus_project_init oplus_frame_boost_init oplus_midas_init oplus_healthinfo_init oplus_levelprotect_init oplus_fg_uid_init oplus_storage_init; do
  if grep -qE "${init_sym}" "$OUT/System.map"; then
    echo "OK init symbol: $init_sym"
  else
    echo "ERROR: init symbol $init_sym missing from System.map!" >&2
    exit 1
  fi
done
if grep -qE "oplus_chg_sapphire_init" "$OUT/System.map"; then
  echo "ERROR: oplus_chg_sapphire_init must not be present when OPLUS_CHG is removed!" >&2
  exit 1
fi
run_nice make -C "$COMMON" O="$OUT" ARCH=arm64 LLVM=1 LLVM_IAS=1 LOCALVERSION= \
  KBUILD_BUILD_USER=root KBUILD_BUILD_HOST=sanketrohilla -j"$BUILD_JOBS" \
  modules
print_stats "Phase 2 end"

KREL=$(cat "$OUT/include/config/kernel.release")
echo "kernel.release=$KREL"
EXPECTED_KREL="${KV}${LOCALVERSION}"
[ "$KREL" = "$EXPECTED_KREL" ] || { echo "MISMATCH: $KREL != $EXPECTED_KREL"; exit 1; }
fi

if [ "$STAGE" = "gki" ]; then
  echo "=== Pruning intermediate GKI objects for Stage 2 handoff ==="
  rm -f "$OUT/vmlinux.o" "$OUT/vmlinux.unstripped" "$OUT"/.tmp_vmlinux*
  find "$OUT" -mindepth 2 -type f \
    ! -path "$OUT/scripts/*" ! -path "$OUT/tools/*" \
    \( -name '*.o' -o -name '*.a' -o -name '.*.cmd' -o -name '*.mod' -o -name '*.mod.c' -o -name '*.symversions' -o -name '*.d' \) \
    -delete
  [ -f "$OUT/arch/arm64/boot/Image" ] && [ -f "$OUT/vmlinux" ] && [ -f "$OUT/Module.symvers" ]
  echo "=== DONE STAGE=gki ($KREL / $VAR_LABEL / $LTO_SUFFIX) ==="
  exit 0
fi

KREL=$(cat "$OUT/include/config/kernel.release")
echo "kernel.release=$KREL"
EXPECTED_KREL="${KV}${LOCALVERSION}"
[ "$KREL" = "$EXPECTED_KREL" ] || { echo "MISMATCH: $KREL != $EXPECTED_KREL"; exit 1; }

echo "=== Phase 3: Build soc, tapas-extra (incl. stm_nfc_i2c.ko, ashmem.ko), adsprpc-515 ==="
print_stats "Phase 3 start"
run_nice make -C "$COMMON" O="$OUT" ARCH=arm64 LLVM=1 LLVM_IAS=1 -j"$BUILD_JOBS" M="$SOC" \
  KBUILD_BUILD_USER=root KBUILD_BUILD_HOST=sanketrohilla \
  NOSTDINC_FLAGS="-nostdinc -I$SOC/include -I$SOC/include/uapi -I$SOC/arch/arm64/include" \
  KCFLAGS="-Wno-error -Werror=incompatible-function-pointer-types -include $SOC/gen/autoconf_vendor.h -I$COMMON -Wno-missing-prototypes -Wno-missing-declarations" \
  modules 2>&1 | tee "$LOGDIR/soc.log"
find "$SOC" -name '*.ko' -exec cp -f {} "$PAYLOAD/" \;
find "$SOC" -type f \( -name '*.o' -o -name '*.a' -o -name '.*.cmd' -o -name '*.mod' -o -name '*.mod.c' \) -delete

run_nice make -C "$COMMON" O="$OUT" ARCH=arm64 LLVM=1 LLVM_IAS=1 -j"$BUILD_JOBS" M="$VENDOR/tapas-extra" \
  SOC="$SOC" KBUILD_BUILD_USER=root KBUILD_BUILD_HOST=sanketrohilla \
  KBUILD_EXTRA_SYMBOLS="$SOC/Module.symvers" \
  KCFLAGS="-Werror=incompatible-function-pointer-types" modules 2>&1 | tee "$LOGDIR/tapas_extra.log"
find "$VENDOR/tapas-extra" -name '*.ko' -exec cp -f {} "$PAYLOAD/" \;
find "$VENDOR/tapas-extra" -type f \( -name '*.o' -o -name '*.a' -o -name '.*.cmd' -o -name '*.mod' -o -name '*.mod.c' \) -delete

run_nice make -C "$COMMON" O="$OUT" ARCH=arm64 LLVM=1 LLVM_IAS=1 -j"$BUILD_JOBS" M="$VENDOR/xiaomi/adsprpc-515" \
  SOC="$SOC" KBUILD_BUILD_USER=root KBUILD_BUILD_HOST=sanketrohilla \
  KBUILD_EXTRA_SYMBOLS="$SOC/Module.symvers" \
  KCFLAGS="-Werror=incompatible-function-pointer-types -include $ASSETS/tp-autoconf.h" modules 2>&1 | tee "$LOGDIR/adsprpc.log"
find "$VENDOR/xiaomi/adsprpc-515" -name '*.ko' -exec cp -f {} "$PAYLOAD/" \;
find "$VENDOR/xiaomi/adsprpc-515" -type f \( -name '*.o' -o -name '*.a' -o -name '.*.cmd' -o -name '*.mod' -o -name '*.mod.c' \) -delete
print_stats "Phase 3 end"

echo "=== Phase 4: Build all 13 techpacks ==="
TPCONF="$ASSETS/tp-autoconf.h"
MMINC="$TP/synx-kernel/msm/synx $TP/synx-kernel/include $TP/synx-kernel/include/uapi $TP/synx-kernel/include/uapi/synx/media $TP/mm-drivers/hw_fence/include $TP/mm-drivers/hfi_core/inc $TP/mm-drivers/msm_ext_display/include $TP/mm-drivers/sync_fence/include $TP/securemsm-kernel/hdcp $TP/securemsm-kernel/include $TP/securemsm-kernel/include/linux $TP/dsp-kernel/include"
RMINC="%D/include %D/include/uapi/linux $TP/datarmnet/core $TP/datarmnet-ext/mem $TP/datarmnet-ext/mem/include $TP/datarmnet-ext/mem/include/uapi/linux $TP/dataipa/drivers/platform/msm/include $TP/dataipa/drivers/platform/msm/include/uapi"
TP_UFLAGS="-UCONFIG_QCOM_DCVS -UCONFIG_QCOM_DCVS_MODULE -UCONFIG_QCOM_CX_IPEAK -UCONFIG_QCOM_CX_IPEAK_MODULE -UCONFIG_QSEECOM_PROXY -UCONFIG_QSEECOM_PROXY_MODULE -UCONFIG_QCOM_VA_MINIDUMP -UCONFIG_QCOM_VA_MINIDUMP_MODULE -UCONFIG_QCOM_LLCC -UCONFIG_QCOM_LLCC_MODULE -UCONFIG_QCOM_COMMAND_DB -UCONFIG_QCOM_COMMAND_DB_MODULE -UCONFIG_MSM_PERFORMANCE -UCONFIG_MSM_PERFORMANCE_MODULE -UCONFIG_QCOM_PANEL_EVENT_NOTIFIER -UOPLUS_FEATURE_DISPLAY -UCONFIG_OPLUS_FEATURE_DISPLAY -UOPLUS_ARCH_EXTENDS -UCONFIG_OPLUS_ARCH_EXTENDS -UOPLUS_FEATURE_CAMERA_COMMON -UCONFIG_OPLUS_FEATURE_CAMERA_COMMON -UCONFIG_SPECTRA_OPLUS -Werror=incompatible-function-pointer-types"

SYMS="$SOC/Module.symvers"
addsym() { case " $SYMS " in *" $1 "*) ;; *) SYMS="$SYMS $1";; esac; }

REPOS=(
  "touch|touch-drivers|TOUCH_ROOT=%D CONFIG_ARCH_KHAJE=y CONFIG_MSM_TOUCH=m|$TP/touch-drivers/include|-DCONFIG_ARCH_KHAJE=1 -DCONFIG_MSM_TOUCH=1"
  "securemsm|securemsm-kernel|SSG_MODULE_ROOT=%D CONFIG_DISABLE_TEST_MODULES=y CONFIG_ARCH_KHAJE=y|$TP/securemsm-kernel/include $TP/securemsm-kernel/include/linux|-DCONFIG_ARCH_KHAJE=1"
  "rmnet_core|datarmnet/core|RMNET_CORE_ROOT=%D CONFIG_ARCH_KHAJE=y|$RMINC|-DCONFIG_ARCH_KHAJE=1"
  "rmnet_wlan|datarmnet-ext/wlan|RMNET_CORE_INC_DIR=$TP/datarmnet/core CONFIG_ARCH_KHAJE=y|$RMINC|-DCONFIG_ARCH_KHAJE=1"
  "mmrm|mmrm-driver|MMRM_ROOT=%D CONFIG_MSM_MMRM=m CONFIG_ARCH_KHAJE=y|$MMINC|-DCONFIG_ARCH_KHAJE=1"
  "display|display-drivers|DISPLAY_ROOT=%D CONFIG_DRM_MSM=m CONFIG_ARCH_KHAJE=y CONFIG_DRM_OPLUS=n CONFIG_DRM_OPLUS_NOTIFY=n|$TP/securemsm-kernel/include $TP/securemsm-kernel/include/linux $TP/mm-drivers/msm_ext_display/include|-DCONFIG_ARCH_KHAJE=1 -DCONFIG_DRM_MSM=1"
  "graphics|graphics-kernel|KGSL_PATH=%D CONFIG_ARCH_KHAJE=y CONFIG_QCOM_KGSL=m CONFIG_ARM_SMMU=m|$MMINC|-DCONFIG_ARCH_KHAJE=1 -DCONFIG_QCOM_KGSL=1 -DCONFIG_ARM_SMMU=1"
  "camera|camera-kernel|CAMERA_KERNEL_ROOT=%D KERNEL_ROOT=$COMMON MODNAME=camera CONFIG_ARCH_KHAJE=y CONFIG_ARCH_BENGAL=y|$TP/securemsm-kernel/include $TP/securemsm-kernel/include/linux|-DCONFIG_ARCH_KHAJE=1 -DCONFIG_ARCH_BENGAL=1"
  "video|video-driver|VIDEO_ROOT=%D CONFIG_ARCH_KHAJE=y|$TP/securemsm-kernel/include $TP/securemsm-kernel/include/linux|-DCONFIG_ARCH_KHAJE=1"
  "audio|audio-kernel|AUDIO_ROOT=%D MODNAME=audio_dlkm CONFIG_ARCH_KHAJE=y|$MMINC|-DCONFIG_ARCH_KHAJE=1"
  "wlan_platform|wlan/platform|WLAN_PLATFORM_ROOT=%D CONFIG_ARCH_KHAJE=y CONFIG_CNSS_UTILS=m CONFIG_CNSS_GENL=m CONFIG_WCNSS_MEM_PRE_ALLOC=m CONFIG_CNSS_QMI_SVC=m CONFIG_CNSS_OUT_OF_TREE=y CONFIG_ICNSS2=m CONFIG_ICNSS2_QMI=y|$RMINC|-DCONFIG_ARCH_KHAJE=1"
  "bt|bt-kernel|BT_ROOT=%D CONFIG_ARCH_KHAJE=y CONFIG_MSM_BT_POWER=m CONFIG_BTFM_SLIM=m CONFIG_I2C_RTC6226_QCA=m|$MMINC|-DCONFIG_ARCH_KHAJE=1"
  "wlan|wlan/qcacld-3.0|WLAN_ROOT=%D WLAN_COMMON_ROOT=../qca-wifi-host-cmn MODNAME=wlan DEVNAME=wlan WLAN_CTRL_NAME=wlan WLAN_PROFILE=wlan CONFIG_ARCH_KHAJE=y CONFIG_CNSS_OUT_OF_TREE=y CONFIG_ICNSS2=m CONFIG_QCA_CLD_WLAN=m|$RMINC|-DCONFIG_ARCH_KHAJE=1"
)

for entry in "${REPOS[@]}"; do
  IFS='|' read -r name dir vars incs defs <<<"$entry"
  D="$TP/$dir"
  P=$(dirname "$D")
  vars=${vars//%D/$D}; vars=${vars//%P/$P}
  incs=${incs//%D/$D}; incs=${incs//%P/$P}
  EI=""; for i in $incs; do EI="$EI -I$i"; done
  TP_JOBS="$BUILD_JOBS"
  TP_LLD_THREADS=2
  if [ "$name" = "wlan" ]; then
    TP_JOBS=${WLAN_JOBS:-$BUILD_JOBS}
    TP_LLD_THREADS=1
  fi
  print_stats "Phase 4:$name start (j=$TP_JOBS, lld_threads=$TP_LLD_THREADS)"
  if ! LLD_THREADS="$TP_LLD_THREADS" run_nice make -C "$COMMON" O="$OUT" ARCH=arm64 LLVM=1 LLVM_IAS=1 M="$D" -j"$TP_JOBS" modules \
    KERNEL_SRC="$COMMON" KERNEL_ROOT="$COMMON" \
    KBUILD_BUILD_USER=root KBUILD_BUILD_HOST=sanketrohilla \
    CONFIG_ARCH_KHAJE=y KBUILD_EXTRA_SYMBOLS="$SYMS" \
    NOSTDINC_FLAGS="-nostdinc -I$SOC/include -I$SOC/include/uapi$EI" \
    KCFLAGS="-Wno-error -include $TPCONF $TP_UFLAGS $defs" $vars > "$LOGDIR/$name.log" 2>&1; then
    echo "ERROR: techpack '$name' build failed; tail of $LOGDIR/$name.log:" >&2
    tail -n 120 "$LOGDIR/$name.log" >&2 || true
    if [ "${TP_ALLOW_FAIL:-0}" = 1 ]; then echo "  SKIPPED $name (TP_ALLOW_FAIL)"; continue; fi
    exit 1
  fi
  [ -f "$D/Module.symvers" ] && cp "$D/Module.symvers" "$LOGDIR/$name.symvers" && addsym "$LOGDIR/$name.symvers"
  find "$D" -name '*.ko' -exec cp -f {} "$TPMODS/" \;
  if [ "$name" = "wlan" ] && [ -f "$TPMODS/wlan.ko" ]; then
    mv -f "$TPMODS/wlan.ko" "$TPMODS/qca_cld3_wlan.ko"
  fi
  echo "  built $name: $(find "$D" -name '*.ko' | wc -l) .ko"
  find "$D" -type f \( -name '*.o' -o -name '*.a' -o -name '.*.cmd' -o -name '*.mod' -o -name '*.mod.c' \) -delete
  print_stats "Phase 4:$name end"
done

echo "=== Phase 5: Gate 2 (0 brk #0x55, 0 pointer warnings, exact vermagic) ==="
grep -rnE "incompatible-function-pointer-types|ERROR: modpost" "$LOGDIR"/*.log && [ "${TP_ALLOW_FAIL:-0}" != 1 ] && exit 1 || true
for k in "$PAYLOAD"/*.ko "$TPMODS"/*.ko; do
  if llvm-objdump -d "$k" 2>/dev/null | grep -qE "brk\s+#0x55"; then
    echo "FAIL brk #0x55 in $k" >&2; exit 1
  fi
  vm=$(modinfo -F vermagic "$k")
  case "$vm" in
    "$KREL"\ *) ;;
    *) echo "FAIL vermagic in $k: $vm" >&2; exit 1 ;;
  esac
done

if [ "${SKIP_TAPAS_PACKAGE:-0}" = 1 ]; then
  echo "=== Phase 6 skipped (SKIP_TAPAS_PACKAGE=1) ==="
  exit 0
fi
echo "=== Phase 6: Stage 1 + Stage 2 + AnyKernel3 Packaging ($VAR_LABEL / $LTO_SUFFIX) ==="
STAGE1_TAR="$WS_ROOT/stage1_modules.tar.gz"
VDLKM_IMG="$WS_ROOT/vdlkm_tapas.img"
STRIP_BIN="$(command -v llvm-strip)"
MKFS_EROFS="$(command -v mkfs.erofs)"
FSCK_EROFS="$(command -v fsck.erofs)"

python3 "$SCRIPTS/build_stage1_ci.py" \
  --kout "$OUT" --soc "$SOC" --payload "$PAYLOAD" --tpmods "$TPMODS" \
  --qcom-mods "$WS_ROOT/qcom-modules" --vendor-dir "$VENDOR" \
  --assets "$ASSETS" --strip "$STRIP_BIN" --check-modules "$SCRIPTS/check_modules.py" \
  --out-tar "$STAGE1_TAR"

python3 "$SCRIPTS/build_vendor_dlkm_ci.py" \
  --kout "$OUT" --soc "$SOC" --payload "$PAYLOAD" --tpmods "$TPMODS" \
  --qcom-mods "$WS_ROOT/qcom-modules" --vendor-dir "$VENDOR" \
  --assets "$ASSETS" --strip "$STRIP_BIN" --check-modules "$SCRIPTS/check_modules.py" \
  --mkfs-erofs "$MKFS_EROFS" --fsck-erofs "$FSCK_EROFS" \
  --out-img "$VDLKM_IMG"

AK3_WORK="$WS_ROOT/ak3_work"
rm -rf "$AK3_WORK"
cp -a "$AK3_TPL" "$AK3_WORK"
rm -rf "$AK3_WORK/boot-files"
cp -f "$OUT/arch/arm64/boot/Image" "$AK3_WORK/Image"
cp -f "$STAGE1_TAR" "$AK3_WORK/stage1_modules.tar.gz"
cp -f "$VDLKM_IMG" "$AK3_WORK/vdlkm_tapas.img"

VER_TAG=""
ZIP_NAME="AnyKernel3-${KV}-tapas-topaz-${VAR_LABEL}-${LTO_SUFFIX}.zip"

sed -i "s/^kernel\.string=.*/kernel.string=${KREL} (${VAR_LABEL}\/${LTO_SUFFIX}) by sanketrohilla/" "$AK3_WORK/anykernel.sh"
cat > "$AK3_WORK/banner" <<EOF
========================================
  ${KREL} Universal AK3
  Variant : ${VAR_LABEL} (${LTO_SUFFIX})
  Devices : tapas / topaz (SM6225)
  Android : 13 - 18+ (Stage1 + DLKM)
  Guard   : Baseband-Guard + BBR + MGLRU + sm6225-IO
========================================
EOF

(cd "$AK3_WORK" && zip -r9 "$OUT_DIR/$ZIP_NAME" . -x '*.git*')
(cd "$OUT_DIR" && sha256sum "$ZIP_NAME" > SHA256SUMS && cat SHA256SUMS)
echo "=== DONE: $OUT_DIR/$ZIP_NAME ==="
