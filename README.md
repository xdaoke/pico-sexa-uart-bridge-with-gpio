Raspberry Pi Pico USB 转串口桥（7 路 CDC）
==========================================

> **本项目是 [8086net/pico-sexa-uart-bridge](https://github.com/8086net/pico-sexa-uart-bridge) 的 fork**，在其基础上重排引脚、移除 LED 与 I2C，新增 GPIO 命令口、双核看门狗与门磁监控。完整来源见文末「历史与上游关联」。

本固件把 Raspberry Pi Pico / Pico 2（或任意 RP2040 / RP2350 / RP2354 板卡）
变成一个 **USB 转 6 路 UART + 1 路 GPIO 控制命令口** 的桥接器。

- 6 路 UART 对应 6 个 USB CDC 虚拟串口，兼容 Linux、macOS、Windows 10+ 内置的
  CDC 驱动，插入后自动枚举为 `/dev/ttyACM*`。
- 第 7 个 CDC 是 GPIO 命令口：上位机通过文本指令控制 Pico 的 GPIO 电平、
  上下拉和电平变化监控。
- 本版本已 **移除 I2C（i2c-tiny-usb）功能**，不再需要内核驱动和 udev new_id 规则。
- 本版本已 **移除所有 LED**（UART 活动灯、I2C 灯、电源灯），释放出的引脚可作 GPIO 使用。

配套硬件 "PicoUART6" 可在 [ThePiHut](https://thepihut.com/products/picouart6) 购买。

编译与烧录
----------
需要 pico-sdk 子模块和 ARM 交叉编译工具链。在项目目录执行：

```bash
git submodule update --init --recursive
./build.sh
```

`build.sh` 会分别生成 Pico（RP2040）和 Pico 2（RP2350）两个版本的 UF2：
`build-pico/uart_i2c_bridge.uf2` 和 `build-pico2/uart_i2c_bridge.uf2`。
按住 BOOTSEL 键上电进入 USB 大容量存储模式，把 UF2 拷入即可。

引脚分配
--------
引脚号可在 `uart-i2c-bridge.c` 的 `UART_ID[]` 中修改。下表括号内为 Pico 排针
的物理脚号，其余为 GPIO 编号。

| UART | GPIO TX | GPIO RX | 排针脚号(TX/RX) | 实现方式   |
|:----:|:-------:|:-------:|:---------------:|:----------:|
| 0    | GPIO0   | GPIO1   | 1 / 2           | 硬件 uart0 |
| 1    | GPIO2   | GPIO3   | 4 / 5           | PIO sm0    |
| 2    | GPIO4   | GPIO5   | 6 / 7           | 硬件 uart1 |
| 3    | GPIO6   | GPIO7   | 9 / 10          | PIO sm1    |
| 4    | GPIO8   | GPIO9   | 11 / 12         | PIO sm2    |
| 5    | GPIO10  | GPIO11  | 14 / 15         | PIO sm3    |

6 路 UART 连续占用 GPIO 0-11，接线整齐。可被命令口控制的空闲 GPIO：
**12、13、14、15、16、17、18、19、20、21、22、26、27、28**。
（GPIO 23-25 在标准 Pico 上未引出；GPIO 26、27 原为 I2C 引脚，本版本移除 I2C 后已释放。）
UART 占用的引脚会被命令解析器拒绝，以防误改串口配置。

GPIO 命令口
-----------
第 7 个 CDC 专用作 GPIO 控制。在 Ubuntu 上它表现为某个 `/dev/ttyACM*` 设备；
装了 udev 规则后固定为 `/dev/pico_gpio`（见下文"udev 规则"）。若未装规则，可用
`gpio_ctl.py --find` 自动识别：向每个口发 `PING`，回 `PONG` 的即为命令口。
以任意波特率、8N1 打开，发送以换行符（CR 或 LF）结尾的 ASCII 命令：

| 命令                 | 说明                                    |
|:---------------------|:----------------------------------------|
| `PING`               | 返回 `PONG`，用于识别命令口             |
| `HELP`               | 列出所有命令                            |
| `INIT <pin> <dir>`   | 初始化方向：dir 0=输入，1=输出          |
| `SET <pin>`          | 配置为输出并置高                        |
| `CLR <pin>`          | 配置为输出并置低                        |
| `WRITE <pin> <0\|1>` | 输出低 / 高                             |
| `READ <pin>`         | 读取电平，返回 `0` 或 `1`               |
| `PULL <pin> <m>`     | 输入上下拉：m 0=无，1=上拉，2=下拉      |
| `MON <pin> <e>`      | 电平监控：e 0=关，1=上升沿，2=下降沿，3=双边沿 |

命令执行成功返回 `OK\r\n`，无效命令或参数返回 `ERR\r\n`。
开启 `MON` 后，每次电平变化都会以 `EVT <pin> <level> <ms>\r\n` 的格式主动上报，
其中 `<ms>` 为自开机以来的毫秒数。

串口号和通道的对应关系
----------------------
Windows 下 COM 号由系统分配，与固件接口号无固定对应；`MI_xx` 才是固件写死的 USB
接口号（`MI_xx` 的十六进制值 ÷ 2 = CDC 序号）。在 Windows 上运行 `port_map_win.py`
可查到当前 COM 号与通道的真实对应（VID 3171 / PID 0060）：

```bash
python3 port_map_win.py
```

输出示例（来源：PowerShell）：

| COM   | MI  | CDC | Channel   | Pins      |
|:-----:|:---:|:---:|:----------|:----------|
| COM11 | 00  | 0   | UART0     | GPIO0/1   |
| COM8  | 02  | 1   | UART1     | GPIO2/3   |
| COM10 | 04  | 2   | UART2     | GPIO4/5   |
| COM13 | 06  | 3   | UART3     | GPIO6/7   |
| COM12 | 08  | 4   | UART4     | GPIO8/9   |
| COM14 | 0A  | 5   | UART5     | GPIO10/11 |
| COM9  | 0C  | 6   | GPIO命令口 | -         |

COM 号在不同 PC 上可能不同，程序应按此表动态解析，不要硬编码。
`python3 port_map_win.py --json` 可输出结构化结果供上位机读取。

使用示例（pyserial）：

```python
import serial
s = serial.Serial('/dev/ttyACM6', 115200, timeout=1)
def cmd(x):
    s.write((x + '\n').encode())
    return s.readline().decode().strip()
print(cmd('SET 18'))        # -> OK
print(cmd('READ 18'))       # -> 1
print(cmd('PULL 19 1'))     # -> OK，GPIO19 上拉
print(cmd('MON 19 3'))      # -> OK，随后可读到 EVT 事件行
```

也可使用仓库自带的 `gpio_ctl.py`：

```bash
python3 gpio_ctl.py --find                         # 查找命令口
python3 gpio_ctl.py /dev/ttyACM6 SET 18            # GPIO18 置高
python3 gpio_ctl.py /dev/ttyACM6 READ 18           # 读取 GPIO18
python3 gpio_ctl.py /dev/ttyACM6 MON 19 3 --watch  # 监控 GPIO19 双边沿
```

udev 规则（推荐、非必须）
----------------
内核按枚举顺序分配 `/dev/ttyACM*`，重枚举后**编号和通道对应关系都可能变化**
（这次的 `ttyACM3` 下次可能是命令口）。`90-PicoUART6.rules` 按 VID/PID + USB
接口号生成固定别名，装上后上层不必关心 ttyACM 号：

| 别名 | 对应 | 用途 |
|:---|:---|:---|
| `/dev/pico_uart0`  -  `/dev/pico_uart5` | 6 路 UART | 串口透传 |
| `/dev/pico_gpio` | 第 7 个 CDC | GPIO 命令口 |

### 安装（在 ARM 主板上执行）

1. 把规则文件复制到 udev 目录：
   ```bash
   sudo cp 90-PicoUART6.rules /etc/udev/rules.d/
   ```

2. 重载规则并触发（这样不必等重新插拔）：
   ```bash
   sudo udevadm control --reload-rules && sudo udevadm trigger
   ```

3. 重新插拔设备后验证：
   ```bash
   ls -l /dev/pico_*
   ```
   应看到 7 个符号链接，分别指向 `ttyACM0` - `ttyACM6`。

### 排查：某个链接没出现

先查该口实际的接口号：

```bash
udevadm info -q property -n /dev/ttyACM6 | grep ID_USB_INTERFACE_NUM
```

少数内核把 tty 挂在数据接口（奇数号）。若实测值与规则中写的（命令口 `12`，
UART 为 `00`/`02`/…/`10`）不符，把规则文件中对应那行的数字改成实测值，再重跑第 2 步。

### 关于权限

规则中的 `MODE="0666"` 让普通用户可直接读写串口。若将来移除规则，需把运行
上位机的用户加入 `dialout` 组：

```bash
sudo usermod -aG dialout $USER   # 重新登录后生效
```

命令口还有一层保险：`gpio_ctl.py --find` 和门磁监控脚本 `door_monitor.js` 都能
按 VID/PID + PING 自动探测命令口，即使规则未安装、别名未生成也能找到。别名主要为
6 路 UART 提供固定映射。

历史与上游关联
--------------
本仓库在 GitHub 上是 [8086net/pico-sexa-uart-bridge](https://github.com/8086net/pico-sexa-uart-bridge)
的 fork，保留 fork 关系以便追溯。仓库层面的派生链为：

- [harrywalsh/pico-hw_and_pio-uart-gridge](https://github.com/harrywalsh/pico-hw_and_pio-uart-gridge)
  — 硬件 UART + PIO UART 的原始实现，MIT；
- [JoeSc/pico-sexa-uart-bridge](https://github.com/JoeSc/pico-sexa-uart-bridge)
  — 加入活动 LED 与额外的 PIO UART，MIT；
- [8086net/pico-sexa-uart-bridge](https://github.com/8086net/pico-sexa-uart-bridge)
  — 8086 Consultancy 维护的 PicoUART6 硬件版本（VID 3171 / PID 0060），MIT；
- **本仓库** — 在其基础上按新引脚配置重排、移除全部 LED 与 I2C，新增 GPIO 命令口、
  双核看门狗、复位上报及门磁监控上位机。

代码层面还借鉴/合并了另外两条独立源流（非 GitHub fork 关系）：

- [Noltari/pico-uart-bridge](https://github.com/Noltari/pico-uart-bridge)
  — 早期的 Pico UART-USB bridge，MIT（本仓库 `LICENSE.md` 保留其版权声明）；
- [Nicolai-Electronics/rp2040-i2c-interface](https://github.com/Nicolai-Electronics/rp2040-i2c-interface)
  — i2c-tiny-usb 支持，MIT（本版本已移除该功能）。

本固件保留 VID `3171` / PID `0060`，以兼容 PicoUART6 硬件及配套 udev 规则。
所有上游均为 MIT 许可证，本仓库沿用 MIT 并保留各原作者版权声明。

免责声明
--------
本软件按 MIT 许可证提供，不作任何担保，不应在对生命安全、资金或他人造成风险、
不便的场合使用。
