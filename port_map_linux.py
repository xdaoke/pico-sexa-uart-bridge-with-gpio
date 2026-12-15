#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""PicoUART6 串口映射工具 —— Ubuntu / Linux 版

查出每个 /dev/ttyACM* 对应固件里的哪一路 CDC（UART0~5 / GPIO 命令口）。
纯读 sysfs，不依赖 pyserial / udevadm / root 权限。

原理
----
每个 CDC ACM 接口在 sysfs 里都有 bInterfaceNumber（固件固定）：
    接口  0 -> CDC0 -> UART0 (GPIO0/1)        接口  1 同上(数据接口)
    接口  2 -> CDC1 -> UART1 (GPIO2/3)        接口  3 同上
    ...
    接口 12 -> CDC6 -> GPIO 命令口            接口 13 同上

无论 tty 挂在控制接口(偶)还是数据接口(奇)，「接口号 // 2」都得到同一 CDC 序号，
所以推导与内核把 tty 挂在哪个接口无关，也与 ttyACM 的分配顺序无关。

用法
----
    python3 port_map_linux.py            # 表格输出（含 udev 别名）
    python3 port_map_linux.py --json     # JSON 输出（供上位机程序解析）

若系统还没装 90-PicoUART6.rules，别名列会显示 "-"，ttyACM 列仍可用于排查。
"""
import sys
import os
import re
import glob
import json

VID = "3171"
PID = "0060"

# CDC 序号 -> (稳定 key, 通道名, 引脚) —— 与 port_map_win.py 保持一致
CHANNELS = {
    0: ("uart0", "UART0", "GPIO0/1"),
    1: ("uart1", "UART1", "GPIO2/3"),
    2: ("uart2", "UART2", "GPIO4/5"),
    3: ("uart3", "UART3", "GPIO6/7"),
    4: ("uart4", "UART4", "GPIO8/9"),
    5: ("uart5", "UART5", "GPIO10/11"),
    6: ("gpio",  "GPIO命令口", "-"),
}


def read_int(path):
    try:
        with open(path, "r", encoding="ascii") as f:
            return int(f.read().strip(), 16)
    except (OSError, ValueError):
        return None


def find_ids(iface_dir):
    """从接口设备目录向上找 idVendor / idProduct。"""
    d = iface_dir
    for _ in range(8):
        vp = os.path.join(d, "idVendor")
        pp = os.path.join(d, "idProduct")
        if os.path.isfile(vp) and os.path.isfile(pp):
            try:
                with open(vp, encoding="ascii") as f:
                    vid = f.read().strip().lower()
                with open(pp, encoding="ascii") as f:
                    pid = f.read().strip().lower()
                return vid, pid
            except OSError:
                return None, None
        parent = os.path.dirname(d)
        if parent == d:
            break
        d = parent
    return None, None


def udev_aliases():
    """建立 /dev/pico_* 符号链接 -> ttyACM 名的映射。"""
    alias = {}
    for path in glob.glob("/dev/pico_*"):
        try:
            target = os.path.basename(os.path.realpath(path))
        except OSError:
            continue
        if target.startswith("ttyACM"):
            alias[target] = os.path.basename(path)
    return alias


def scan():
    aliases = udev_aliases()
    rows = []
    for tty in sorted(glob.glob("/sys/class/tty/ttyACM*")):
        name = os.path.basename(tty)              # ttyACM0
        iface_dir = os.path.join(tty, "device")   # -> 接口设备目录
        if not os.path.isdir(iface_dir):
            continue
        real = os.path.realpath(iface_dir)

        iface = read_int(os.path.join(real, "bInterfaceNumber"))
        if iface is None:
            # 少数内核把属性放在上层，再试一层
            iface = read_int(os.path.join(os.path.dirname(real), "bInterfaceNumber"))
        if iface is None:
            continue

        vid, pid = find_ids(real)
        if vid != VID or pid != PID:
            continue

        rows.append({
            "iface": iface,
            "mi": "%02X" % iface,
            "port": "/dev/" + name,
            "alias": aliases.get(name, "-"),
        })
    return rows


def build(rows):
    ports = []
    for r in rows:
        cdc = r["iface"] // 2
        if cdc not in CHANNELS:
            continue
        key, channel, pins = CHANNELS[cdc]
        ports.append({
            "key": key, "cdc": cdc, "mi": r["mi"],
            "port": r["port"], "channel": channel, "pins": pins,
            "alias": r["alias"],
        })
    ports.sort(key=lambda p: p["cdc"])
    return {
        "platform": "linux",
        "vid": VID, "pid": PID,
        "count": len(ports), "ports": ports,
    }


def main():
    if not sys.platform.startswith("linux"):
        sys.exit("本脚本仅用于 Ubuntu/Linux；Windows 请用 port_map_win.py")

    data = build(scan())
    if "--json" in sys.argv:
        print(json.dumps(data, ensure_ascii=False, indent=2))
        return

    if not data["ports"]:
        print("未找到 PicoUART6 串口。请检查：")
        print("  1) 设备已插入：ls /dev/ttyACM*")
        print("  2) VID/PID 是否为 %s/%s" % (VID, PID))
        print("     cat /sys/class/tty/ttyACM*/device/../idVendor")
        return

    print("PicoUART6 (VID %s / PID %s) —— 来源: sysfs" % (VID, PID))
    print("Device           IF  CDC  Channel            别名")
    print("---              --  ---  -------            ----")
    for p in data["ports"]:
        print("%-16s %-2s  %-3d  %-18s %s"
              % (p["port"], p["mi"], p["cdc"], p["channel"], p["alias"]))


if __name__ == "__main__":
    main()
