#!/usr/bin/env python3
"""scan_init_cfg.py — 离线清点鸿蒙 init.cfg 对宿主内核/文件系统的要求

为什么需要它：
  鸿蒙 init 跑在 Android 内核上时，它要的东西不是全都有。先把 init.cfg 里所有
  /dev、/sys、/proc、/data 引用和“会真正改系统状态”的命令列出来，才能在上机前
  知道哪条注定失败、要提前建哪些目录。

用法：
  python3 tools/scan_init_cfg.py <init.cfg> [--json out.json] [--mkdir-script out.sh]
  python3 tools/scan_init_cfg.py /home/user/harmony-munch/build/route3/r247-x/etc/init.cfg
"""

import argparse
import json
import re
import sys
from collections import Counter, OrderedDict

DEV = re.compile(r"/dev/[A-Za-z0-9_./-]+")
SYS = re.compile(r"/sys/[A-Za-z0-9_./-]+")
PROC = re.compile(r"/proc/[A-Za-z0-9_./-]+")
DATA = re.compile(r"/data/[A-Za-z0-9_./-]+")

# 在 Android 内核/分区结构上大概率失败的语义
RISKY = [
    ("mount_fstab_sp", "OH 的 fstab 由 /vendor/etc/fstab.${ohos.boot.hardware} 提供，Android 侧没有"),
    ("load_access_token_id", "依赖 /dev/access_token_id（OH 私有 misc 设备），Android 内核没有"),
    ("load_persist_params", "依赖 OH 的 param 服务（/dev/__parameters__）"),
    ("bootchart start", "可忽略，仅统计启动耗时"),
    ("restorecon", "Android 策略下 SELinux 标签不同，permissive 时无害"),
    ("mount configfs", "Android 内核通常已有 /config，重复挂载可能 EBUSY"),
]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("init_cfg")
    ap.add_argument("--json")
    ap.add_argument("--mkdir-script")
    a = ap.parse_args()

    raw = open(a.init_cfg, encoding="utf-8", errors="ignore").read()
    try:
        cfg = json.loads(raw)
    except json.JSONDecodeError as e:
        print(f"init.cfg 不是合法 JSON: {e}", file=sys.stderr)
        return 2

    jobs = cfg.get("jobs", [])
    cmds = []
    for job in jobs:
        for c in job.get("cmds", []):
            cmds.append((job.get("name", "?"), c if isinstance(c, str) else json.dumps(c)))

    devs, sysd, proc, data = Counter(), Counter(), Counter(), Counter()
    hits = OrderedDict((k, []) for k, _ in RISKY)
    for job_name, c in cmds:
        for m in DEV.findall(c):
            devs[m] += 1
        for m in SYS.findall(c):
            sysd[m] += 1
        for m in PROC.findall(c):
            proc[m] += 1
        for m in DATA.findall(c):
            data[m] += 1
        for key, _ in RISKY:
            if c.startswith(key):
                hits[key].append((job_name, c))

    mk = set()
    for job_name, c in cmds:
        if c.startswith("mkdir "):
            parts = c.split()
            if len(parts) >= 2:
                mk.add(parts[1])
    for d in data:
        if not d.endswith("/") and "." not in d.rsplit("/", 1)[-1]:
            mk.add(d)

    report = {
        "init_cfg": a.init_cfg,
        "jobs": [j.get("name") for j in jobs],
        "cmds_total": len(cmds),
        "dev_required": dict(devs.most_common()),
        "sys_written": dict(sysd.most_common()),
        "proc_used": dict(proc.most_common()),
        "data_paths": dict(data.most_common()),
        "risky_cmds": {k: {"why": dict(RISKY)[k], "where": v} for k, v in hits.items() if v},
        "mkdirs": sorted(mk),
    }

    if a.json:
        json.dump(report, open(a.json, "w"), ensure_ascii=False, indent=2)
        print(f"写出 {a.json}")

    if a.mkdir_script:
        lines = ["#!/usr/bin/env bash",
                 "# 由 tools/scan_init_cfg.py 生成：在宿主机上预建鸿蒙 init 需要的目录",
                 "# 用法（设备上，root）：sh prepare-ohos-data.sh /data/ohos",
                 "set -u",
                 'ROOT=${1:-/data/ohos}',
                 'mkdir -p "$ROOT"']
        for d in sorted(mk):
            rel = d.lstrip("/")
            lines.append(f'mkdir -p "$ROOT/{rel}"')
        lines.append('echo "prepared: $ROOT"')
        open(a.mkdir_script, "w").write("\n".join(lines) + "\n")
        print(f"写出 {a.mkdir_script}（{len(mk)} 个目录）")

    print(f"jobs={len(jobs)} cmds={len(cmds)}")
    print(f"/dev 引用 {len(devs)} 种、/sys {len(sysd)} 种、/proc {len(proc)} 种、/data {len(data)} 种")
    print("会失败的命令：")
    if not report["risky_cmds"]:
        print("  无")
    for k, v in report["risky_cmds"].items():
        print(f"  {k:22s} x{len(v['where']):<2d} {v['why']}")
    print("需要预建的目录前 10：", ", ".join(report["mkdirs"][:10]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
