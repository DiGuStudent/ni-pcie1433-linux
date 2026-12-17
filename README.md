# ni-pcie1433-linux

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)

[简体中文](README.md) | [English](README_EN.md)

原生 Linux 用户态 **NI PCIe-1433** Camera Link 图像采集卡驱动与 SDK（基于 Linux `vfio-pci` + Type1 IOMMU + VFIO MSI + 多块链式循环 Scatter-Gather DMA），**无需编译内核模块**，即编即用。

> **开源协议**：MIT License，详见 [LICENSE](LICENSE)。  
> **固件免责声明**：本仓库**不包含**任何第三方专有固件或闭源驱动二进制文件。用户需从自身合法获得的官方 NI Vision Acquisition Software 介质中提取板卡对应的 Virtex-5 FPGA 位流文件 `Class07.dat`，并通过 `--dat` 参数或 `PCIE1433_BITSTREAM` 环境变量提供。National Instruments / NI / Camera Link 均为其各自所有者的商标。

---

## 核心特性

- **全模式 Camera Link 支持**：
  - **Base**（1/2/3-tap，8/10/12/14/16-bit 及 RGB32）
  - **Medium**（4-tap，8/10/12-bit）
  - **Full**（4/8-tap，8-bit）
  - **80-bit (Deca)**：**10-tap 8-bit** 与 **8-tap 10-bit**（FPGA 原生解包为 `uint16_t` 小端序）
- **面阵（Area-Scan）与零间隔连续线阵（Continuous Line-Scan）**：
  - 面阵模式自动排空 16 字节 FPGA 硬件帧尾（8B 状态 + 8B 64-bit 帧号），连续采图长期零偏移；
  - 线阵连续环采自动配置 `fast_rearm` 与 `ROI_Y_LEN = 0`（0 字节帧尾），实现跨帧零丢行无缝切帧。
- **高性能零拷贝环形 DMA**：多块链式循环 SGL + VFIO MSI 中断（自动回退 INTx / 轮询），实测持续带宽可达 **627 MiB/s**。
- **Camera Link 串口（CLSerial 16550A UART）**：支持 `9600 / 19200 / 38400 / 57600 / 115200 / 230400 / 460800 / 921600 bps` 双向二进制/ASCII 收发。
- **硬件诊断与辅助能力**：硬件 ROI 裁剪、板卡内置 FPGA 测试图发生器（`2D Ramp` 等 6 种图案，无需接相机即可全链路自检）、PoCL 供电控制、像素时钟锁定检测、Virtex-5 SYSMON 片上温度读取。
- **开箱即用**：同时提供 C 共享库 `libpcie1433.so`、命令行工具 `pcie1433_cli` 与 Python/NumPy SDK `pcie1433.py`。

---

## 环境要求

- Linux x86_64（已在 Linux 6.x / 7.0 内核实测通过）
- BIOS/内核开启 IOMMU（`intel_iommu=on` 或 `amd_iommu=on`）与 `vfio-pci` 模块
- GCC / Make（C11），Python 3 + NumPy（可选，仅 `pcie1433.py` 需要）
- 硬件：NI PCIe-1433（PCI ID `1093:c4c4`，Subsystem `1093:74b6`）及用户自备的 `Class07.dat`

---

## 快速开始

### 1. 编译
```bash
git clone https://github.com/DiGuStudent/ni-pcie1433-linux.git
cd ni-pcie1433-linux
make
```
编译产出：
- `./pcie1433_cli` — 命令行探测、串口、抓图与流压测工具
- `./libpcie1433.so` — C 动态库（供 C/C++ 或 `pcie1433.py` 调用）

可选安装到 `/usr/local`：
```bash
sudo make install
```

### 2. 准备 FPGA 位流 `Class07.dat`
程序按以下优先级自动查找 `Class07.dat`：
1. 命令行 `--dat /path/to/Class07.dat`（或 Python `PCIe1433(dat_path=...)`）
2. 环境变量 `export PCIE1433_BITSTREAM=/path/to/Class07.dat`
3. 当前目录 `./Class07.dat` 或 `./firmware/Class07.dat`
4. `/usr/local/share/pcie1433/Class07.dat` 或 `/usr/share/pcie1433/Class07.dat`

### 3. 绑定 `vfio-pci`（每次开机或雷电扩展坞热插拔后执行一次）
```bash
sudo ./scripts/bind_vfio.sh
```
> 脚本会自动识别 `1093:c4c4 (subsys 1093:74b6)`、关闭热插拔槽位上容易引起 `pciehp` 掉线的 `reset_method`、绑定 `vfio-pci` 并赋予 `/dev/vfio/<group>` 读写权限。

### 4. 配置锁页内存上限 `RLIMIT_MEMLOCK`（大分辨率 / 多缓冲环采必做）
Linux 普通用户默认 `ulimit -l` 仅为 **8 MiB**。当环形缓冲总字节数（`单帧字节数 × 缓冲数`）超过 8 MiB 时，VFIO `VFIO_IOMMU_MAP_DMA` 会返回 `ENOMEM`。建议一次性放开当前用户的锁页上限：

```bash
# 1. PAM 登录会话
echo "$USER soft memlock unlimited" | sudo tee /etc/security/limits.d/99-pcie1433.conf
echo "$USER hard memlock unlimited" | sudo tee -a /etc/security/limits.d/99-pcie1433.conf

# 2. Ubuntu/GNOME 桌面会话（可选，确保桌面终端也继承 unlimited）
sudo mkdir -p /etc/systemd/user.conf.d
printf "[Manager]\nDefaultLimitMEMLOCK=infinity\n" | sudo tee /etc/systemd/user.conf.d/99-memlock.conf
```
注销重新登录（或在当前终端执行 `su - $USER`）后，确认 `ulimit -l` 输出 `unlimited`。

---

## 使用说明

### 1. 命令行工具 `pcie1433_cli`

#### 硬件探测 / 时钟 / PoCL
```bash
export PCIE1433_BITSTREAM=/path/to/Class07.dat

# 探测板卡、加载 FPGA、读取芯片温度、PoCL 状态、相机像素时钟与 memlock 上限
./pcie1433_cli probe

# 单独检测相机像素时钟是否锁定 (YES / NO)
./pcie1433_cli clock

# 查询或开关 PoCL 供电
./pcie1433_cli pocl status
./pcie1433_cli pocl on
./pcie1433_cli pocl off
```

#### Camera Link 串口通信（16550A UART）
支持波特率：`9600, 19200, 38400, 57600, 115200, 230400, 460800, 921600`（8N1）：
```bash
# 发送 ASCII 指令并读取应答
./pcie1433_cli uart 115200 "VER\r\n" --read-ms 500

# 发送十六进制二进制指令并读取应答
./pcie1433_cli uart 115200 --hex "01020304" --read-ms 500

# 仅被动监听相机主动推送的数据包（例如周期状态/温度遥测帧）
./pcie1433_cli uart 115200 --listen --read-ms 1500
```

#### 无相机硬件自检（内置 2D Ramp 测试图 + 逐像素校验）
```bash
# Base 2-tap 8-bit 单帧 + 逐像素校验
./pcie1433_cli grab --mode base --width 640 --height 480 --bpp 8 --taps 2 --test 6 --verify-ramp --out base.pgm

# Full 8-tap 8-bit 200 帧连续环形流 + 末帧校验
./pcie1433_cli stream --mode full --width 1024 --height 512 --bpp 8 --taps 8 --test 6 --frames 200 --buffers 4 --verify-ramp

# 80-bit Deca 10-tap 8-bit 200 帧连续流 + 末帧校验
./pcie1433_cli stream --mode 80bit --width 1280 --height 512 --bpp 8 --taps 10 --test 6 --frames 200 --buffers 4 --verify-ramp

# 80-bit Deca 8-tap 10-bit 200 帧连续流（FPGA 原生输出 16-bit LE 解包像素）
./pcie1433_cli stream --mode 80bit --width 1024 --height 512 --bpp 10 --taps 8 --test 6 --frames 200 --buffers 4

# 硬件 ROI 裁剪测试
./pcie1433_cli grab --mode base --width 640 --height 480 --roi 128,64,256,128 --bpp 8 --taps 2 --test 6 --verify-ramp --out roi.pgm
```

#### 真实 Camera Link 相机采集（去掉 `--test` 或 `--test 0`）
```bash
# 80-bit Deca 10-tap 8-bit 面阵相机
./pcie1433_cli stream --mode 80bit --width 2048 --height 1088 --bpp 8 --taps 10 --linescan 0 --dval 1 --frames 100 --buffers 4 --out cam.pgm

# 80-bit Deca 10-tap 8-bit 线阵相机（忽略 DVAL，零间隔连续行采集）
./pcie1433_cli stream --mode 80bit --width 4096 --height 1024 --bpp 8 --taps 10 --linescan 1 --dval 0 --frames 100 --buffers 4 --out linecam.raw
```

### 2. Python / NumPy SDK (`pcie1433.py`)
```python
from pcie1433 import PCIe1433, CL_TEST_NONE

with PCIe1433(dat_path="/path/to/Class07.dat") as cam:
    print(f"FPGA Temp: {cam.temperature_c:.2f} C, Pixel Clock Locked: {cam.detect_pixel_clock()}")

    # Camera Link 串口读写示例 (115200 bps, 8N1)
    rx = cam.uart_exchange(115200, bytes.fromhex("01020304"), timeout_ms=500)
    print("UART RX:", rx.hex(" "))

    # 配置 80-bit Deca 10-tap 8-bit 采集
    cfg = cam.make_config(
        mode="80bit",
        width=1280,
        height=512,
        bpp=8,
        taps=10,
        linescan=False,
        dval_mode=1,
        test_image=CL_TEST_NONE,
    )

    # 单帧采集 -> NumPy ndarray
    frame = cam.grab(cfg)
    print("Snap:", frame.shape, frame.dtype)

    # 连续零拷贝环形流
    for seq, img in cam.stream(cfg, num_buffers=4):
        print(f"frame #{seq}: shape={img.shape} min={img.min()} max={img.max()}")
        if seq >= 50:
            break
```

### 3. C API 集成 (`pcie1433.h` + `libpcie1433.so`)
链接 `-lpcie1433` 并包含 `pcie1433.h` 即可在 C/C++ 项目中直接调用 `pcie1433_open`、`pcie1433_load_fpga_dat`、`pcie1433_uart_*`、`pcie1433_grab_single_frame`、`pcie1433_ring_start / wait_frame / buffer / stop`。

---

## 实机测试验证报告（80-bit 与 Camera Link 串口均实测正常）

所有数据均在真实 **NI PCIe-1433** 硬件（`1093:c4c4` / `1093:74b6`，Virtex-5 `XC5VLX50`，Linux x86_64，`vfio-pci` + MSI 中断）上实测获得：

### 1. 板卡全模式 DMA 与逐像素 2D Ramp 校验（实卡测试）
| 模式 | 分辨率 / 位深 / Tap | 单帧验证 | 连续环形流（200 帧，0 丢帧） | 实测带宽 |
|---|---|---|---|---|
| **Base** | `640×480` 8-bit 2-tap | 307,200 像素 **0 误码** | **359.2 FPS**（末帧 0 误码） | **105.2 MiB/s** |
| **Base + 硬件 ROI** | `640×480` → `(128,64,256,128)` | 32,768 像素 **0 误码** | — | — |
| **Base 10/12/16-bit & RGB32** | `640×480` 1/2/3-tap | 硬件错误寄存器 `0x0` | — | — |
| **Medium** | `1024×512` 8/10/12-bit 4-tap | 硬件错误寄存器 `0x0` | — | — |
| **Full** | `1024×512` 8-bit 8-tap | 524,288 像素 **0 误码** | **627.2 FPS**（末帧 0 误码） | **313.6 MiB/s** |
| **80-bit Deca (10-tap 8-bit)** | `1280×512` 8-bit 10-tap | 655,360 像素 **0 误码** | **627.0 FPS**（末帧 0 误码） | **391.9 MiB/s** |
| **80-bit Deca (8-tap 10-bit)** | `1024×512` 10-bit 8-tap (`x_zones=2, tpx=4`) | `uint16` `0..1023`，`err=0x0` | **626.7 FPS**（`200/200` 帧） | **626.7 MiB/s** |

### 2. 真实 80-bit Camera Link 相机实测正常
- **连接设备**：真实高速 80-bit Deca（10-tap 8-bit）线阵 Camera Link 相机（`linescan=1, dval=0`）。
- **像素时钟**：`pcie1433_detect_pixel_clock()` 稳定返回 **`LOCKED`**。
- **采集与完整性验证**：
  - 连续采集 `50/50` 帧无超时、无 DMA 错误（`FPGA_ERR = 0x0`）；
  - 实测持续硬件采集速率达 **587.5 MiB/s**，实时行频约 **~20,000 lines/s**；
  - 逐行校验相机嵌入式 16-bit 递增行计数器：帧内及跨帧边界全部严格递增 `+1`，**0 丢行、0 错位**。

### 3. 真实 Camera Link 串口（CLSerial UART）双向通讯实测正常
- **通讯参数**：`115200 bps, 8N1`（PCIe-1433 16550A UART，8 字节寄存器步进，专用波特率编码 `DLL=0x10`）。
- **被动接收（Camera → Host）**：连续稳定接收相机每秒周期上报的遥测数据包，0 丢包、0 帧错误。
- **主动指令应答（Host → Camera → Host）**：向相机下发多条 8 字节二进制控制指令（增益/工作模式控制），均在 **~5 ms** 内完整收到相机回传的 8 字节应答帧，收发字节完全一致。

---

## 常见问题排查

1. **`open /dev/vfio/<group> failed`**：请先运行 `sudo ./scripts/bind_vfio.sh`，并确认内核已开启 IOMMU（`dmesg | grep -i iommu`）。
2. **`VFIO_IOMMU_MAP_DMA: Cannot allocate memory (ENOMEM)`**：当前 shell 的 `ulimit -l`（默认 8 MiB）小于环形 DMA 缓冲总大小，请按上文第 4 步放开 `RLIMIT_MEMLOCK` 或减小 `--buffers`。
3. **接真实线阵相机超时**：线阵相机通常无 `FVAL` 脉冲且不使用 `DVAL`，请显式传入 `--linescan 1 --dval 0`，并先用 `./pcie1433_cli clock` 确认像素时钟为 `LOCKED`。
4. **雷电 / PCIe 热插拔扩展坞关闭程序后设备掉线**：`scripts/bind_vfio.sh` 已通过清空设备 `reset_method` 规避内核 Secondary Bus Reset 引发的 `pciehp` 断链。

---

## License

本项目采用 [MIT License](LICENSE) 开源。
