#!/usr/bin/env python3
"""鸿蒙 system 镜像离线预检（DSU 前置）。

用法:
    python3 preflight/check_system.py <system 目录> [--json out.json]

检查三类事实：
  1. 关键进程是否齐（init / samgr / hilogd / render_service / appspawn）
  2. 每个 ELF 的 DT_NEEDED 是否在镜像内闭合（缺库 = 起不来）
  3. 被引用的 /dev/* 是否落在 miro 内核已知能力内

退出码 = FAIL 条数。
"""
import json
import os
import re
import struct
import sys

ESSENTIAL = ["system/bin/init", "system/bin/samgr", "system/bin/hilogd",
             "system/bin/render_service", "system/bin/appspawn"]
LIB_DIRS = ["system/lib64", "system/lib", "lib64", "lib"]

# miro（K80 Pro）内核已确认支持的字符设备家族
KNOWN_DEV = {
    "binder", "hwbinder", "vndbinder", "ashmem", "fuse", "kmsg", "bbox",
    "null", "zero", "random", "urandom", "tty", "console", "ptmx", "pts",
    "shm", "block", "mapper", "cpuset", "cpuctl", "memcg", "unix", "stune",
    "blkio", "uclamp", "__parameters__", "dma_heap", "dri", "input", "log",
}


def elf_needed(path):
    """返回 DT_NEEDED 列表；非 ELF 或解析失败返回 None。"""
    try:
        with open(path, "rb") as f:
            if f.read(4)[:4] != b"\x7fELF":
                return None
            f.seek(0)
            d = f.read()
        if d[4] != 2:
            return None
    except OSError:
        return None
    try:
        e_shoff, = struct.unpack_from("<Q", d, 0x28)
        e_shentsize, e_shnum, _ = struct.unpack_from("<HHH", d, 0x3A)
        secs = []
        for i in range(e_shnum):
            off = e_shoff + i * e_shentsize
            sh_type, = struct.unpack_from("<I", d, off + 4)
            sh_offset, sh_size = struct.unpack_from("<QQ", d, off + 0x18)
            sh_link, = struct.unpack_from("<I", d, off + 0x28)
            secs.append({"type": sh_type, "off": sh_offset, "size": sh_size,
                         "link": sh_link})
        dyn = next((s for s in secs if s["type"] == 6), None)
        if not dyn:
            return []
        strs = secs[dyn["link"]]
        out = []
        for i in range(dyn["size"] // 16):
            tag, val = struct.unpack_from("<qQ", d, dyn["off"] + i * 16)
            if tag == 1:
                s = strs["off"] + val
                e = d.index(b"\0", s)
                out.append(d[s:e].decode("utf-8", "replace"))
            elif tag == 0:
                break
        return out
    except (struct.error, ValueError, IndexError):
        return None


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    root = sys.argv[1]
    out_json = None
    if "--json" in sys.argv:
        out_json = sys.argv[sys.argv.index("--json") + 1]

    report = []

    def add(level, item, detail):
        report.append({"level": level, "item": item, "detail": detail})

    if not os.path.isdir(root):
        add("FAIL", "root", f"{root} 不是目录")
        return emit(report, out_json)

    # 1. 关键进程
    for rel in ESSENTIAL:
        p = os.path.join(root, rel)
        if os.path.isfile(p):
            add("PASS", rel, f"{os.path.getsize(p)} B")
        else:
            add("FAIL", rel, "缺失")

    # 2. 库索引
    have = set()
    for d in LIB_DIRS:
        base = os.path.join(root, d)
        if not os.path.isdir(base):
            continue
        for dirpath, _dirs, files in os.walk(base):
            for fn in files:
                have.add(fn)
    add("INFO", "lib index", f"{len(have)} 个库文件名")

    # 3. DT_NEEDED 闭包 + /dev 引用
    missing = {}
    elf_count = 0
    dev_refs = {}
    pat = re.compile(rb"/dev/[A-Za-z0-9_./-]{2,40}")
    for dirpath, _dirs, files in os.walk(root):
        for fn in files:
            p = os.path.join(dirpath, fn)
            if os.path.islink(p) or not os.path.isfile(p):
                continue
            need = elf_needed(p)
            if need is None:
                continue
            elf_count += 1
            for n in need:
                if n not in have and not n.startswith("ld-"):
                    missing.setdefault(n, []).append(os.path.relpath(p, root))
            try:
                with open(p, "rb") as f:
                    for m in set(pat.findall(f.read())):
                        key = m.decode("utf-8", "replace").split("/")[2]
                        dev_refs.setdefault(key, set()).add(os.path.relpath(p, root))
            except OSError:
                pass

    add("INFO", "ELF 文件", f"{elf_count} 个")
    if missing:
        detail = "; ".join(f"{k}←{v[0]}" for k, v in list(missing.items())[:12])
        add("FAIL", "DT_NEEDED 闭包", f"{len(missing)} 个缺库: {detail}")
    else:
        add("PASS", "DT_NEEDED 闭包", "全部闭合")

    # 4. 内核接口
    unknown = {k: sorted(v)[:3] for k, v in dev_refs.items() if k not in KNOWN_DEV}
    add("INFO", "/dev 引用种类", f"{len(dev_refs)} 种")
    if unknown:
        add("WARN", "/dev 超出 miro 已知能力",
            json.dumps(unknown, ensure_ascii=False)[:400])
    else:
        add("PASS", "/dev 引用", "全部落在 miro 已知能力内")

    return emit(report, out_json)


def emit(report, out_json):
    fails = 0
    for r in report:
        if r["level"] == "FAIL":
            fails += 1
        print(f'{r["level"]:<4} {r["item"]:<28} {r["detail"]}')
    if out_json:
        with open(out_json, "w", encoding="utf-8") as f:
            json.dump({"pass": fails == 0, "report": report}, f, ensure_ascii=False, indent=1)
    print(f"RESULT {fails}")
    return fails


if __name__ == "__main__":
    sys.exit(main())
