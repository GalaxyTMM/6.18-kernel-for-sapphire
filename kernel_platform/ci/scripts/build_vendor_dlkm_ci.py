#!/usr/bin/env python3
"""Stage 2 (vendor_dlkm unpadded lz4hc,9 EROFS) assembler for GitHub Actions CI."""
import argparse
import os
import re
import shutil
import subprocess

EXCLUDE_GKI_MODS = {"icc_bengal_rpm", "irq_qcom_mpm", "qcom_common", "qcom_tzmem", "qnoc_qos_bengal", "rpm_proc"}
NON_KHAJE_SOC_RE = re.compile(
    r"^(?:audiocorecc|cambistmclkcc|camcc|dispcc\d?|ecpricc|evacc|gcc|"
    r"gpu2cc|gpucc|gxclkctl|lpass(?:audio|core)?cc|lpass-gfm|mmcc|negcc|"
    r"nsscc|nwgcc|segcc|tcsrcc|videocc|apcs|apss|ipq|clk-cbf|clk-cpu|"
    r"qnoc-sm|a53-pll)(?:[-_].*)?\.ko$"
)
EXCLUDE_GKI_SYMVERS_RE = re.compile(
    r"\tdrivers/mmc/host/cqhci\t"
    r"|\tdrivers/interconnect/qcom/(icc-bengal-rpm|qnoc-qos-bengal)\t"
    r"|\tdrivers/remoteproc/qcom_common\t"
    r"|\tdrivers/firmware/qcom/qcom_tzmem\t"
)


def is_test_module(fn):
    return fn.startswith("test_") or fn.endswith(("_test.ko", "-test.ko")) or "-test-" in fn or "kunit" in fn


def norm_name(fn):
    return fn[:-3].replace("-", "_")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--kout", required=True)
    ap.add_argument("--soc", required=True)
    ap.add_argument("--payload", required=True)
    ap.add_argument("--tpmods", required=True)
    ap.add_argument("--qcom-mods", required=True)
    ap.add_argument("--vendor-dir", required=True)
    ap.add_argument("--assets", required=True)
    ap.add_argument("--strip", required=True)
    ap.add_argument("--check-modules", required=True)
    ap.add_argument("--mkfs-erofs", required=True)
    ap.add_argument("--fsck-erofs", required=True)
    ap.add_argument("--out-img", required=True)
    args = ap.parse_args()

    with open(os.path.join(args.kout, "include/config/kernel.release")) as f:
        krel = f.read().strip()

    work = "/tmp/ci_vdlkm_work"
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work, exist_ok=True)
    shutil.copytree(os.path.join(args.assets, "vendor_dlkm_etc"), os.path.join(work, "etc"))
    mod_dir = os.path.join(work, "lib/modules")
    os.makedirs(mod_dir, exist_ok=True)

    staged = {}
    for label, sdir in [("gate4", args.payload), ("soc", args.soc), ("tpmods", args.tpmods), ("out-gki", args.kout)]:
        for r, _ds, fs in os.walk(sdir):
            for fn in sorted(fs):
                if not fn.endswith(".ko") or is_test_module(fn):
                    continue
                if fn in {"qcom-dload-mode.ko", "qcom_dload_mode.ko", "qcom_va_minidump.ko"}:
                    continue
                n = norm_name(fn)
                if label == "out-gki":
                    if n in EXCLUDE_GKI_MODS or NON_KHAJE_SOC_RE.match(fn):
                        continue
                if n not in staged:
                    staged[n] = os.path.join(r, fn)

    for src in staged.values():
        dst = os.path.join(mod_dir, os.path.basename(src))
        shutil.copy2(src, dst)
        subprocess.run([args.strip, "--strip-debug", dst], check=True)

    gki_sv = "/tmp/ci_vdlkm_gki.symvers"
    with open(os.path.join(args.kout, "Module.symvers")) as rf, open(gki_sv, "w") as wf:
        for line in rf:
            if not EXCLUDE_GKI_SYMVERS_RE.search(line):
                wf.write(line)

    cmd = ["python3", "-I", args.check_modules, "--kernelrelease", krel,
           "--symvers", gki_sv, "--symvers", os.path.join(args.soc, "Module.symvers")]
    seen = set()
    for base in [args.qcom_mods, args.vendor_dir]:
        for r, _ds, fs in os.walk(base):
            if "Module.symvers" in fs:
                sv = os.path.join(r, "Module.symvers")
                if sv not in seen:
                    seen.add(sv)
                    cmd.extend(["--symvers", sv])
    cmd.append(mod_dir)
    subprocess.run(cmd, check=True)

    dm_root = os.path.join(work, "depmod_root")
    dm_dir = os.path.join(dm_root, "lib/modules", krel)
    os.makedirs(dm_dir, exist_ok=True)
    for f in os.listdir(mod_dir):
        if f.endswith(".ko"):
            shutil.copy2(os.path.join(mod_dir, f), dm_dir)
    subprocess.run(["depmod", "-b", dm_root, "-F", os.path.join(args.kout, "System.map"), krel], check=True)

    deps_map = {}
    with open(os.path.join(dm_dir, "modules.dep")) as rf, open(os.path.join(mod_dir, "modules.dep"), "w") as wf:
        for line in rf:
            line = line.strip()
            if not line:
                continue
            mod, dlist = line.split(":", 1)
            mb = os.path.basename(mod.strip())
            dbs = [os.path.basename(d.strip()) for d in dlist.split() if d.strip()]
            deps_map[mb] = dbs
            out_line = f"/vendor/lib/modules/{mb}:"
            if dbs:
                out_line += " " + " ".join(f"/vendor/lib/modules/{d}" for d in dbs)
            wf.write(out_line + "\n")

    for meta in ["modules.alias", "modules.softdep", "modules.symbols", "modules.devname"]:
        src = os.path.join(dm_dir, meta)
        if os.path.exists(src):
            shutil.copy2(src, mod_dir)

    stock_sd = os.path.join(args.assets, "modules.softdep")
    if os.path.exists(stock_sd):
        with open(stock_sd) as sf, open(os.path.join(mod_dir, "modules.softdep"), "a") as df:
            df.write("\n# Additional platform softdeps\n")
            for line in sf:
                if not line.startswith("#") and line.strip():
                    df.write(line)

    for blk in ["modules.blocklist", "system_dlkm.modules.blocklist"]:
        src = os.path.join(args.assets, blk)
        if os.path.exists(src):
            shutil.copy2(src, mod_dir)

    visited, load_order = set(), []

    def visit(m):
        if m in visited:
            return
        visited.add(m)
        for d in deps_map.get(m, []):
            visit(d)
        load_order.append(m)

    visit("socinfo.ko")
    for f in sorted(os.listdir(mod_dir)):
        if f.endswith(".ko"):
            visit(f)

    blocklist = {"msm_sysstats.ko", "qcom-dload-mode.ko", "qcom_dload_mode.ko", "qcom_va_minidump.ko"}
    blk_path = os.path.join(mod_dir, "modules.blocklist")
    if os.path.exists(blk_path):
        with open(blk_path) as bf:
            for line in bf:
                parts = line.strip().split()
                if len(parts) >= 2 and parts[0] == "blocklist":
                    blocklist.add(parts[1] + ".ko")
                    blocklist.add(parts[1].replace("-", "_") + ".ko")

    filtered_load = [m for m in load_order if m not in blocklist and os.path.exists(os.path.join(mod_dir, m))]
    with open(os.path.join(mod_dir, "modules.load"), "w") as lf:
        for m in filtered_load:
            lf.write(m + "\n")

    shutil.rmtree(dm_root, ignore_errors=True)
    os.makedirs(os.path.dirname(os.path.abspath(args.out_img)), exist_ok=True)
    if os.path.exists(args.out_img):
        os.remove(args.out_img)

    subprocess.run([
        args.mkfs_erofs, "-z", "lz4hc,9", "-C", "4096",
        "--mount-point", "/vendor_dlkm",
        "--file-contexts", os.path.join(args.assets, "vendor_dlkm_file_contexts"),
        args.out_img, work,
    ], check=True)
    subprocess.run([args.fsck_erofs, args.out_img], check=True)
    print(f"[+] Built & verified {args.out_img} ({os.path.getsize(args.out_img)} bytes, {len(staged)} modules)")


if __name__ == "__main__":
    main()
