#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""PicoUART6 串口映射工具 —— Windows 10 / 11 版

查出每个 COM 号对应固件里的哪一路 CDC（UART0~5 / GPIO 命令口）。

原理
----
Windows 给 7 个 CDC 各建一个串口设备，其 PnP 实例 ID 里带 MI_xx，
xx 是 USB 配置描述符里的接口号（固件固定：0,2,4,6,8,10,12）。
因此 MI_xx / 2 = CDC 序号，与 Windows 分配的 COM 号无关：

    MI_00 -> CDC0 -> UART0 (GPIO0/1)
    MI_02 -> CDC1 -> UART1 (GPIO2/3)
    MI_04 -> CDC2 -> UART2 (GPIO4/5)
    MI_06 -> CDC3 -> UART3 (GPIO6/7)
    MI_08 -> CDC4 -> UART4 (GPIO8/9)
    MI_0A -> CDC5 -> UART5 (GPIO10/11)
    MI_0C -> CDC6 -> GPIO 命令口

用法
----
    python port_map_win.py            # 表格输出
    python port_map_win.py --json     # JSON 输出（供上位机程序解析）

无需第三方库。优先用系统自带 PowerShell 枚举「当前连接」的设备；
若 PowerShell 不可用，回退到读注册表（并过滤掉已拔掉的历史记录）。
"""
import sys
import re
import json
import subprocess

VID = "3171"
PID = "0060"

# CDC 序号 -> (稳定 key, 通道名, 引脚)
CHANNELS = {
    0: ("uart0", "UART0", "GPIO0/1"),
    1: ("uart1", "UART1", "GPIO2/3"),
    2: ("uart2", "UART2", "GPIO4/5"),
    3: ("uart3", "UART3", "GPIO6/7"),
    4: ("uart4", "UART4", "GPIO8/9"),
    5: ("uart5", "UART5", "GPIO10/11"),
    6: ("gpio",  "GPIO命令口", "-"),
}

PS_SCRIPT = r"""
Get-PnpDevice -Class Ports |
  Where-Object { $_.InstanceId -like '*VID_3171&PID_0060*' -and $_.Status -eq 'OK' } |
  ForEach-Object {
    $id   = $_.InstanceId
    $name = $_.FriendlyName
    $mi   = [regex]::Match($id,   'MI_([0-9A-Fa-f]{2})').Groups[1].Value
    $com  = [regex]::Match($name, 'COM\d+').Groups[0].Value
    if ($mi -and $com) { '{0},{1},{2}' -f $mi, $com, ($name -replace ',', ' ') }
  }
"""


def mi_to_cdc(mi):
    """MI 十六进制字符串 -> CDC 序号。奇数(数据接口)同除以 2，故也兼容。"""
    return int(mi, 16) // 2


def scan_powershell():
    """用 WMI/PnP 枚举当前连接的端口，返回 [(mi, com, name), ...]。"""
    out = subprocess.check_output(
        ["powershell.exe", "-NoProfile", "-NonInteractive", "-Command", PS_SCRIPT],
        text=True, encoding="ascii", errors="ignore",
        stderr=subprocess.DEVNULL, timeout=20,
    )
    rows = []
    for line in out.splitlines():
        parts = line.strip().split(",", 2)
        if len(parts) == 3 and re.fullmatch(r"[0-9A-Fa-f]{2}", parts[0]):
            rows.append((parts[0].upper(), parts[1].upper(), parts[2]))
    return rows


def current_coms():
    """从 SERIALCOMM 读出当前存在的 COM 号集合，用于过滤注册表历史记录。"""
    import winreg
    coms = set()
    try:
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE,
                            r"HARDWARE\DEVICEMAP\SERIALCOMM") as key:
            i = 0
            while True:
                try:
                    _, value, _ = winreg.EnumValue(key, i)
                except OSError:
                    break
                i += 1
                if isinstance(value, str) and re.fullmatch(r"COM\d+", value):
                    coms.add(value.upper())
    except OSError:
        pass
    return coms


def scan_registry():
    """纯 winreg 兜底方案，返回 [(mi, com, name), ...]。"""
    import winreg
    live = current_coms()
    rows = []
    base = r"SYSTEM\CurrentControlSet\Enum\USB"
    pat = re.compile(r"VID_%s&PID_%s&MI_([0-9A-Fa-f]{2})" % (VID, PID), re.I)
    try:
        with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, base) as usb_key:
            i = 0
            while True:
                try:
                    dev = winreg.EnumKey(usb_key, i)
                except OSError:
                    break
                i += 1
                m = pat.match(dev)
                if not m:
                    continue
                mi = m.group(1).upper()
                try:
                    with winreg.OpenKey(usb_key, dev) as if_key:
                        j = 0
                        while True:
                            try:
                                inst = winreg.EnumKey(if_key, j)
                            except OSError:
                                break
                            j += 1
                            try:
                                dp_path = inst + r"\Device Parameters"
                                with winreg.OpenKey(if_key, dp_path) as dp:
                                    port, _ = winreg.QueryValueEx(dp, "PortName")
                                port = str(port).upper()
                                if port in live:
                                    rows.append((mi, port, "PicoUART6 CDC Serial"))
                            except OSError:
                                continue
                except OSError:
                    continue
    except OSError:
        pass
    return rows


def build(rows):
    """整理成按通道排序的 JSON 结构。"""
    ports = []
    for mi, port, name in rows:
        cdc = mi_to_cdc(mi)
        if cdc not in CHANNELS:
            continue
        key, channel, pins = CHANNELS[cdc]
        ports.append({
            "key": key, "cdc": cdc, "mi": mi,
            "port": port, "channel": channel, "pins": pins,
            "pnp_name": name,
        })
    ports.sort(key=lambda p: p["cdc"])
    return {
        "platform": "win",
        "vid": VID, "pid": PID,
        "count": len(ports), "ports": ports,
    }


def main():
    if sys.platform != "win32":
        sys.exit("本脚本仅用于 Windows 10/11；Ubuntu 请用 port_map_linux.py")

    rows = []
    method = "powershell"
    try:
        rows = scan_powershell()
    except (OSError, subprocess.SubprocessError):
        method = "registry"
    if not rows:
        method = "registry"
        rows = scan_registry()

    data = build(rows)
    if "--json" in sys.argv:
        print(json.dumps(data, ensure_ascii=False, indent=2))
        return

    if not data["ports"]:
        print("未找到 PicoUART6 串口。请检查：")
        print("  1) 设备已插入且驱动正常（设备管理器里应能看到 7 个 USB Serial Device）")
        print("  2) VID/PID 是否为 %s/%s" % (VID, PID))
        print("  3) 当前用户是否有查询 PnP 设备的权限")
        return

    print("PicoUART6 (VID %s / PID %s) —— 来源: %s" % (VID, PID, method))
    print("COM     MI  CDC  Channel            Pins")
    print("---     --  ---  -------            ----")
    for p in data["ports"]:
        print("%-7s %-2s  %-3d  %-18s %s"
              % (p["port"], p["mi"], p["cdc"], p["channel"], p["pins"]))


if __name__ == "__main__":
    main()
