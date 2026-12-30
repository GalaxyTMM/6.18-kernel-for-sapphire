#!/usr/bin/env python3
"""Stage 1 (vendor_boot) modules assembler for GitHub Actions CI."""
import argparse
import os
import re
import shutil
import subprocess

EXCLUDE_GKI_MODS = {
    "coresight", "coresight_etm4x", "coresight_funnel", "coresight_replicator",
    "coresight_trbe", "icc_bengal_rpm", "irq_qcom_mpm", "qcom_common",
    "qcom_pas", "qcom_smem", "qcom_socinfo", "qcom_stats", "qcom_tzmem",
    "qnoc_qos_bengal", "spmi_pmic_arb", "swr_haptics",
}
EXCLUDE_GKI_SYMVERS_RE = re.compile(
    r"\tdrivers/mmc/host/cqhci\t"
    r"|\tdrivers/interconnect/qcom/(icc-bengal-rpm|qnoc-qos-bengal)\t"
    r"|\tdrivers/remoteproc/qcom_common\t"
    r"|\tdrivers/firmware/qcom/qcom_tzmem\t"
)


def is_test_module(fn):
    return fn.startswith("test_") or fn.endswith(("_test.ko", "-test.ko")) or "-test-" in fn or "kunit" in fn


def norm_name(fn):
    return fn[:-3].replace("-", "_") if fn.endswith(".ko") else fn.replace("-", "_")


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
    ap.add_argument("--out-tar", required=True)
    args = ap.parse_args()

    with open(os.path.join(args.kout, "include/config/kernel.release")) as f:
        krel = f.read().strip()

    with open(os.path.join(args.assets, "stage1_modules.load")) as f:
        normal_list = [l.strip() for l in f if l.strip()]
    with open(os.path.join(args.assets, "stage1_modules.load.recovery")) as f:
        rec_list = [l.strip() for l in f if l.strip()]

    for extra in ["qcom_q6v5.ko", "qcom_q6v5_pas.ko", "qcom_sysmon.ko", "rproc_qcom_common.ko", "mdt_loader.ko"]:
        if extra not in rec_list:
            rec_list.append(extra)

    blocklist = {"msm_sysstats.ko", "qcom-dload-mode.ko", "qcom_dload_mode.ko", "qcom_va_minidump.ko"}
    candidates = {}
    for src_dir in [args.payload, args.soc, args.tpmods, args.kout]:
        for r, _ds, fs in os.walk(src_dir):
            for fn in sorted(fs):
                if not fn.endswith(".ko") or is_test_module(fn):
                    continue
                n = norm_name(fn)
                if src_dir == args.kout and n in EXCLUDE_GKI_MODS:
                    continue
                if n in candidates:
                    continue
                candidates[n] = os.path.join(r, fn)

    work = "/tmp/ci_stage1_work"
    shutil.rmtree(work, ignore_errors=True)
    full_dm_root = os.path.join(work, "full_depmod_root")
    full_dm_dir = os.path.join(full_dm_root, "lib/modules", krel)
    os.makedirs(full_dm_dir, exist_ok=True)
    for src in candidates.values():
        shutil.copy2(src, os.path.join(full_dm_dir, os.path.basename(src)))

    sys_map = os.path.join(args.kout, "System.map")
    subprocess.run(["depmod", "-b", full_dm_root, "-F", sys_map, krel], check=True)

    full_deps, full_by_norm = {}, {}
    with open(os.path.join(full_dm_dir, "modules.dep")) as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            mod, dep_str = line.split(":", 1)
            mb = os.path.basename(mod.strip())
            full_deps[mb] = [os.path.basename(d.strip()) for d in dep_str.split() if d.strip()]
            full_by_norm[norm_name(mb)] = mb

    def compute_closure(seeds):
        c_set, c_seed = set(), []

        def add_cl(m):
            mb = full_by_norm.get(norm_name(m))
            if not mb or mb in blocklist or mb in c_set:
                return
            c_set.add(mb)
            for d in full_deps.get(mb, []):
                add_cl(d)
            c_seed.append(mb)

        for sm in seeds:
            add_cl(sm)
        return c_set, c_seed

    normal_set, normal_seed = compute_closure(normal_list)
    rec_set, rec_seed = compute_closure(rec_list)
    stage1_set = normal_set | rec_set

    mod_dir = os.path.join(work, "stage1_mods")
    os.makedirs(mod_dir, exist_ok=True)
    for mb in sorted(stage1_set):
        dst = os.path.join(mod_dir, mb)
        shutil.copy2(os.path.join(full_dm_dir, mb), dst)
        subprocess.run([args.strip, "--strip-debug", dst], check=True)

    dm_root = os.path.join(work, "dm_root")
    dm_dir = os.path.join(dm_root, "lib/modules", krel)
    os.makedirs(dm_dir, exist_ok=True)
    for f in os.listdir(mod_dir):
        if f.endswith(".ko"):
            shutil.copy2(os.path.join(mod_dir, f), dm_dir)
    subprocess.run(["depmod", "-b", dm_root, "-F", sys_map, krel], check=True)
    for f in os.listdir(dm_dir):
        if f.startswith("modules."):
            shutil.copy2(os.path.join(dm_dir, f), mod_dir)

    deps = {}
    with open(os.path.join(dm_dir, "modules.dep")) as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            mod, dep_str = line.split(":", 1)
            deps[os.path.basename(mod.strip())] = [os.path.basename(d.strip()) for d in dep_str.split() if d.strip()]

    softdeps = {
        "rpm-smd.ko": ["rproc_qcom_common.ko", "qcom_glink.ko", "qcom_glink_rpm.ko"],
        "rpm-smd-regulator.ko": ["rpm-smd.ko", "qcom_glink_rpm.ko"],
        "qnoc-bengal.ko": ["rpm-smd.ko", "icc-rpm.ko", "qnoc-qos-rpm.ko", "qcom-mpm.ko"],
        "refgen.ko": ["debug-regulator.ko", "proxy-consumer.ko"],
        "ufs-qcom.ko": ["rpm-smd-regulator.ko", "qnoc-bengal.ko", "phy-qcom-ufs-qmp-v4-khaje.ko", "nvmem_qfprom.ko"],
        "dwc3-msm.ko": ["phy-generic.ko", "phy-msm-snps-hs.ko", "phy-msm-ssusb-qmp.ko", "qti_pmic_glink.ko", "ucsi_qti_glink.ko"],
    }
    for k, v in softdeps.items():
        if k in deps:
            deps[k] = list(dict.fromkeys([d for d in v if d in deps] + deps[k]))

    def topo_sort(target_set, seed_order):
        out, vis = [], set()

        def add_m(m):
            if m in vis or m not in target_set or m not in deps:
                return
            for d in deps.get(m, []):
                add_m(d)
            vis.add(m)
            out.append(m)

        for m in seed_order:
            add_m(m)
        for m in sorted(target_set):
            add_m(m)
        return out

    with open(os.path.join(mod_dir, "modules.load"), "w") as f:
        for m in topo_sort(normal_set, normal_seed):
            f.write(m + "\n")
    with open(os.path.join(mod_dir, "modules.load.recovery"), "w") as f:
        for m in topo_sort(rec_set, rec_seed):
            f.write(m + "\n")

    gki_sv = os.path.join(work, "gki_filtered.symvers")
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

    os.makedirs(os.path.dirname(os.path.abspath(args.out_tar)), exist_ok=True)
    subprocess.run(
        ["tar", "-C", mod_dir, "--owner=0", "--group=0", "--numeric-owner", "-czf", args.out_tar, "."],
        check=True,
    )
    print(f"[+] Built Stage 1 tarball {args.out_tar} ({len(stage1_set)} modules)")


if __name__ == "__main__":
    main()
