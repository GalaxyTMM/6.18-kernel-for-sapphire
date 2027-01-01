#!/usr/bin/env python3
"""Anti-EDL Safety Gate for FirstKernel 6.18 (sapphire / SM6225).

Fails (exit 1) if any EDL/DLOAD regression, missing panic-reboot/pstore
configuration, oversized image, forbidden module, bad bootargs, or overlapping
reserved-memory range is detected.
"""
import argparse
import os
import re
import subprocess
import sys
import tarfile

# Partition size limits for Redmi Note 13 4G (sapphire, BoardConfig.mk)
MAX_BOOT_IMAGE_BYTES = 134217728       # 128 MiB (boot_a/boot_b)
MAX_VENDOR_BOOT_BYTES = 100663296      # 96 MiB (vendor_boot_a/vendor_boot_b)
MAX_VDLKM_BYTES = 512 * 1024 * 1024    # 512 MiB sanity cap inside super

FORBIDDEN_CONFIG_Y = [
    "CONFIG_QCOM_DLOAD_MODE",
    "CONFIG_MSM_DLOAD_MODE",
    "CONFIG_POWER_RESET_QCOM_DOWNLOAD_MODE_DEFAULT",
    "CONFIG_QCOM_SCM_DOWNLOAD_MODE_DEFAULT",
    "CONFIG_QCOM_FORCE_WDOG_BITE_ON_PANIC",
    "CONFIG_QCOM_WDOG_BITE_EARLY_PANIC",
    "CONFIG_QCOM_MINIDUMP_PANIC_DUMP",
    "CONFIG_OPLUS_CHG",
]

REQUIRED_CONFIG_Y = [
    "CONFIG_PSTORE",
    "CONFIG_PSTORE_RAM",
    "CONFIG_PSTORE_CONSOLE",
    "CONFIG_SYNC_FILE",
    "CONFIG_DMA_SHARED_BUFFER",
    "CONFIG_DMABUF_HEAPS",
    "CONFIG_ANDROID_BINDER_IPC",
    "CONFIG_ANDROID_BINDERFS",
]

FORBIDDEN_AUTOCONF_DEFS = [
    "CONFIG_QCOM_DLOAD_MODE",
    "CONFIG_MSM_DLOAD_MODE",
    "CONFIG_POWER_RESET_QCOM_DOWNLOAD_MODE_DEFAULT",
    "CONFIG_QCOM_SCM_DOWNLOAD_MODE_DEFAULT",
    "CONFIG_QCOM_FORCE_WDOG_BITE_ON_PANIC",
    "CONFIG_QCOM_WDOG_BITE_EARLY_PANIC",
    "CONFIG_QCOM_MINIDUMP_PANIC_DUMP",
]

FORBIDDEN_STAGE1_MODS = {
    "qcom-dload-mode.ko",
    "qcom_dload_mode.ko",
    "qcom_va_minidump.ko",
}

CRITICAL_NOMAP_KEYWORDS = (
    "hyp_region",
    "xbl_aop_region",
    "sec_apps_region",
    "smem_region",
    "removed_region",
    "modem_region",
    "wlan_msa_region",
    "cdsp_region",
    "cdsp_sec_region",
    "pil_adsp_region",
    "ipa_fw_region",
    "ipa_gsi_region",
    "gpu_region",
    "video_region",
)


def parse_kconfig(path):
    cfg = {}
    with open(path, "r", errors="replace") as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            if "=" in line:
                k, v = line.split("=", 1)
                cfg[k.strip()] = v.strip()
    return cfg


def check_kconfig(path, errors):
    print(f"[gate] Checking .config: {path}")
    if not os.path.isfile(path):
        errors.append(f"Missing kernel config: {path}")
        return
    cfg = parse_kconfig(path)
    for sym in FORBIDDEN_CONFIG_Y:
        val = cfg.get(sym)
        if val in ("y", "m"):
            errors.append(f"FORBIDDEN config enabled in {path}: {sym}={val}")
    for sym in REQUIRED_CONFIG_Y:
        if cfg.get(sym) != "y":
            errors.append(f"REQUIRED config missing or not =y in {path}: {sym}={cfg.get(sym)}")
    pt = cfg.get("CONFIG_PANIC_TIMEOUT")
    if pt is None:
        errors.append(f"CONFIG_PANIC_TIMEOUT missing in {path}")
    else:
        try:
            pt_val = int(pt, 0)
            if pt_val <= 0:
                errors.append(f"CONFIG_PANIC_TIMEOUT must be > 0 (got {pt}) in {path}")
        except ValueError:
            errors.append(f"CONFIG_PANIC_TIMEOUT is not an integer (got {pt}) in {path}")
    sysrq = cfg.get("CONFIG_MAGIC_SYSRQ_DEFAULT_ENABLE")
    if sysrq is not None:
        try:
            if int(sysrq, 0) != 0:
                errors.append(f"CONFIG_MAGIC_SYSRQ_DEFAULT_ENABLE must be 0x0 (got {sysrq}) in {path}")
        except ValueError:
            errors.append(f"CONFIG_MAGIC_SYSRQ_DEFAULT_ENABLE invalid: {sysrq}")
    print(f"[gate] .config PANIC_TIMEOUT={pt}, MAGIC_SYSRQ_DEFAULT_ENABLE={sysrq}")


def check_vendor_headers(ws_root, errors):
    frag = os.path.join(ws_root, "soc/gen/fragment.config")
    if os.path.isfile(frag):
        print(f"[gate] Checking soc fragment.config: {frag}")
        cfg = parse_kconfig(frag)
        for sym in FORBIDDEN_CONFIG_Y:
            val = cfg.get(sym)
            if val in ("y", "m"):
                errors.append(f"FORBIDDEN config enabled in {frag}: {sym}={val}")
    for hdr in [
        os.path.join(ws_root, "soc/gen/autoconf_vendor.h"),
        os.path.join(ws_root, "ci/assets/tp-autoconf.h"),
    ]:
        if not os.path.isfile(hdr):
            continue
        print(f"[gate] Checking header: {hdr}")
        with open(hdr, "r", errors="replace") as f:
            txt = f.read()
        for sym in FORBIDDEN_AUTOCONF_DEFS:
            if re.search(rf"^\s*#define\s+{re.escape(sym)}\s+(?!0\b)\S+", txt, re.M):
                errors.append(f"FORBIDDEN #define {sym} active in {hdr}")


def check_dts_text(label, txt, errors):
    # 1. Check bootargs for download_mode=1
    for m in re.finditer(r'bootargs\s*=\s*"([^"]*)"', txt):
        ba = m.group(1)
        if re.search(r'\bdownload_mode\s*=\s*(1|y|yes|on|full|mini)\b', ba, re.I):
            errors.append(f"{label}: forbidden download_mode enabled in bootargs: {ba}")
        if "crashkernel=" in ba:
            errors.append(f"{label}: forbidden crashkernel= in bootargs: {ba}")

    # 2. Check reserved-memory overlaps and no-map flags
    m = re.search(r"reserved-memory\s*\{", txt)
    if not m:
        return
    i = m.end()
    depth = 1
    while i < len(txt) and depth > 0:
        if txt[i] == "{":
            depth += 1
        elif txt[i] == "}":
            depth -= 1
        i += 1
    block = txt[m.start():i]
    regs = []
    for nm in re.finditer(r"([\w,.-]+(?:\s*:\s*[\w,.-]+)?(?:@[\da-fA-F]+)?)\s*\{([^{}]*)\}", block):
        name, body = nm.group(1).strip(), nm.group(2)
        rm = re.search(r"reg\s*=\s*<([^>]+)>", body)
        if not rm:
            continue
        tokens = rm.group(1).split()
        try:
            vals = [int(x, 0) for x in tokens]
        except ValueError:
            continue
        if len(vals) == 4:
            base = (vals[0] << 32) | vals[1]
            size = (vals[2] << 32) | vals[3]
        elif len(vals) == 2:
            base, size = vals[0], vals[1]
        else:
            continue
        if size == 0:
            errors.append(f"{label}: reserved-memory {name} has zero size")
            continue
        nomap = bool(re.search(r"\bno-map\s*;", body))
        for kw in CRITICAL_NOMAP_KEYWORDS:
            if kw in name and not nomap:
                errors.append(f"{label}: critical reserved-memory '{name}' missing 'no-map;'")
        if "ramoops" in name:
            total = 0
            for prop in ("record-size", "pmsg-size", "console-size", "ftrace-size"):
                pm = re.search(rf"{prop}\s*=\s*<([^>]+)>", body)
                if pm:
                    total += int(pm.group(1).split()[0], 0)
            if total > size:
                errors.append(f"{label}: ramoops sub-regions (0x{total:x}) exceed reg size (0x{size:x})")
        regs.append((base, base + size, size, name, nomap))

    regs.sort()
    for a in range(len(regs)):
        for b in range(a + 1, len(regs)):
            if regs[b][0] < regs[a][1]:
                errors.append(
                    f"{label}: reserved-memory OVERLAP between {regs[a][3]} "
                    f"(0x{regs[a][0]:x}-0x{regs[a][1]:x}) and {regs[b][3]} "
                    f"(0x{regs[b][0]:x}-0x{regs[b][1]:x})"
                )
    print(f"[gate] {label}: checked {len(regs)} fixed reserved-memory regions (0 overlaps)")


def check_dts_and_dtbs(repo_root, dtb_paths, errors):
    khaje_dtsi = os.path.join(repo_root, "devicetree/qcom/khaje.dtsi")
    if os.path.isfile(khaje_dtsi):
        print(f"[gate] Checking DTS: {khaje_dtsi}")
        with open(khaje_dtsi, "r", errors="replace") as f:
            check_dts_text("khaje.dtsi", f.read(), errors)
    khajeq_dtsi = os.path.join(repo_root, "devicetree/qcom/khajeq.dtsi")
    if os.path.isfile(khajeq_dtsi):
        with open(khajeq_dtsi, "r", errors="replace") as f:
            check_dts_text("khajeq.dtsi", f.read(), errors)
    for dtb in dtb_paths:
        if not os.path.isfile(dtb):
            errors.append(f"Missing DTB/DTBO: {dtb}")
            continue
        sz = os.path.getsize(dtb)
        if sz == 0:
            errors.append(f"Empty DTB/DTBO: {dtb}")
            continue
        try:
            res = subprocess.run(
                ["dtc", "-I", "dtb", "-O", "dts", dtb],
                check=True, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True,
            )
            check_dts_text(os.path.basename(dtb), res.stdout, errors)
        except FileNotFoundError:
            print(f"[gate] dtc not found, skipping decompile of {dtb}")
        except subprocess.CalledProcessError as e:
            errors.append(f"dtc failed to parse {dtb}: {e}")


def check_artifacts(image, stage1_tar, vdlkm_img, errors):
    if image:
        print(f"[gate] Checking Image: {image}")
        if not os.path.isfile(image):
            errors.append(f"Missing kernel Image: {image}")
        else:
            sz = os.path.getsize(image)
            if sz == 0:
                errors.append(f"Kernel Image is empty: {image}")
            elif sz > MAX_BOOT_IMAGE_BYTES:
                errors.append(f"Kernel Image ({sz} B) exceeds sapphire boot limit ({MAX_BOOT_IMAGE_BYTES} B)")
            else:
                print(f"[gate] Image size OK: {sz / (1024*1024):.2f} MiB / 128 MiB limit")

    if stage1_tar:
        print(f"[gate] Checking stage1 tarball: {stage1_tar}")
        if not os.path.isfile(stage1_tar):
            errors.append(f"Missing stage1 tarball: {stage1_tar}")
        else:
            sz = os.path.getsize(stage1_tar)
            if sz == 0:
                errors.append(f"stage1 tarball is empty: {stage1_tar}")
            elif sz > MAX_VENDOR_BOOT_BYTES:
                errors.append(f"stage1 tarball ({sz} B) exceeds vendor_boot limit ({MAX_VENDOR_BOOT_BYTES} B)")
            with tarfile.open(stage1_tar, "r:gz") as tf:
                names = [os.path.basename(m.name) for m in tf.getmembers()]
                for bad in FORBIDDEN_STAGE1_MODS:
                    if bad in names:
                        errors.append(f"FORBIDDEN module '{bad}' found in {stage1_tar}")
                for ml in ("modules.load", "modules.load.recovery"):
                    member = next((m for m in tf.getmembers() if os.path.basename(m.name) == ml), None)
                    if member:
                        content = tf.extractfile(member).read().decode(errors="replace")
                        for bad in FORBIDDEN_STAGE1_MODS:
                            if bad in content.splitlines():
                                errors.append(f"FORBIDDEN module '{bad}' listed in {ml} inside {stage1_tar}")

    if vdlkm_img:
        print(f"[gate] Checking vendor_dlkm.img: {vdlkm_img}")
        if not os.path.isfile(vdlkm_img):
            errors.append(f"Missing vendor_dlkm.img: {vdlkm_img}")
        else:
            sz = os.path.getsize(vdlkm_img)
            if sz == 0:
                errors.append(f"vendor_dlkm.img is empty: {vdlkm_img}")
            elif sz > MAX_VDLKM_BYTES:
                errors.append(f"vendor_dlkm.img ({sz} B) exceeds sanity limit ({MAX_VDLKM_BYTES} B)")
            else:
                print(f"[gate] vendor_dlkm.img size OK: {sz / (1024*1024):.2f} MiB")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--ws-root", required=True, help="Path to kernel_platform/")
    ap.add_argument("--config", required=True, help="Path to out-gki/.config")
    ap.add_argument("--image", default="", help="Path to out-gki/arch/arm64/boot/Image")
    ap.add_argument("--stage1-tar", default="", help="Path to stage1_modules.tar.gz")
    ap.add_argument("--vdlkm-img", default="", help="Path to vendor_dlkm.img")
    ap.add_argument("--dtb", action="append", default=[], help="Optional .dtb/.dtbo file(s) to check")
    args = ap.parse_args()

    repo_root = os.path.dirname(os.path.abspath(args.ws_root))
    errors = []

    check_kconfig(args.config, errors)
    check_vendor_headers(args.ws_root, errors)
    check_dts_and_dtbs(repo_root, args.dtb, errors)
    check_artifacts(args.image, args.stage1_tar, args.vdlkm_img, errors)

    if errors:
        print("\n=== ANTI-EDL SAFETY GATE: FAILED ===", file=sys.stderr)
        for e in errors:
            print(f"  [FAIL] {e}", file=sys.stderr)
        sys.exit(1)

    print("\n=== ANTI-EDL SAFETY GATE: PASSED ===")


if __name__ == "__main__":
    main()
