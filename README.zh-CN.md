# WiFiToEth

[English README](README.md)

WiFiToEth 使用 ESP-12F 连接 2.4 GHz Wi-Fi 热点，再通过 W5500 为只有网口的设备提供 IPv4 网络连接。

## 主要功能

- **Wi-Fi 转以太网。** ESP-12F 以 STA 模式连接上游热点，W5500 以 MACRAW 模式收发以太网帧。固件通过 IPv4 伪桥接转发流量，保留客户端的 IP 地址和端口，无需额外的 IP NAT。上游热点看到的是 ESP-12F 的 Wi-Fi MAC。
- **转发上游 DHCP。** 有线客户端从上游路由器获取 IPv4 地址、子网掩码、默认网关和 DNS。
- **有线网页配网。** 在 [192.168.200.64](http://192.168.200.64/) 选择扫描到的热点或手动输入 SSID 和密码。连接成功后显示 `已连接热点：SSID(BSSID)`。手动断开后可刷新热点列表，也可恢复已保存的连接。
- **保存和恢复连接。** 热点配置保存在 LittleFS。设备上电自动连接已保存的热点，意外掉线后会重试。手动断开会暂停本次运行期间的自动重连，直到用户发起连接。

## 硬件与接线

| 硬件 | 用途 | 本项目使用的型号 |
| --- | --- | --- |
| ESP-12F 开发板 | 主控和 Wi-Fi，模组内使用 ESP8266EX | [天猫商品链接](https://detail.tmall.com/item.htm?id=610454990415&mi_id=0000XmsnGfm2OytfOEo1r1GWMnzwRxNauo8SKOkA49w26VM) |
| W5500 模块 | SPI 连接的 10/100 Mbps 以太网接口 | [淘宝商品链接](https://item.taobao.com/item.htm?abbucket=7&id=650495592712&mi_id=0000Su3YKOnuukZByeheK77jSt14Si-hU-1tnlJHZ2q1CiM&ns=1&skuId=6207165007726) |

| ESP-12F | W5500 | 信号 |
| --- | --- | --- |
| GPIO14 | SCLK | SPI 时钟 |
| GPIO12 | MISO | W5500 输出 |
| GPIO13 | MOSI | W5500 输入 |
| **GPIO16** | **CS / SCSn** | SPI 片选，低电平有效 |
| GPIO4 | RST / RSTn | W5500 复位 |
| GPIO5 | INT / INTn | 中断引脚。固件以轮询方式收包，此线可留空 |
| GND | GND | 共地 |

SPI 信号使用 3.3 V 逻辑。两块模块按各自板上的电源引脚标注供电。[W5500 芯片资料](https://docs.wiznet.io/Product/Chip/Ethernet/W5500)

GPIO15 在 ESP8266 复位时需要保持低电平。当前接线将 W5500 的 CS 放在 GPIO16，GPIO15 保留启动下拉。用作片选的 GPIO16 应与 ESP-12F 自身的 RST 断开。[ESP8266 启动电平说明](https://docs.espressif.com/projects/esptool/en/latest/esp8266/advanced-topics/boot-mode-selection.html)

## 开发框架

- **构建工具** PlatformIO，环境名为 `esp12f`，板型为 `esp12e`。配置见 [platformio.ini](platformio.ini)。
- **固件框架** Espressif 8266 平台 `4.2.1`，ESP8266 Arduino Core `3.1.2`。
- **网络和存储** lwIP 2、Arduino Core 自带的 W5500 驱动与 `ESP8266WebServer`，LittleFS 用于保存热点配置。

## 编译与烧录

在 VS Code 中用 PlatformIO 打开本项目，也可以在仓库根目录执行以下命令。

```sh
pio run -e esp12f
pio run -e esp12f -t upload
pio device monitor -e esp12f
```

编译产物位于 `.pio/build/esp12f/firmware.bin`。项目默认使用 `COM5` 和 `115200` 波特率的串口监视器。请将 [platformio.ini](platformio.ini) 中的 `upload_port` 和 `monitor_port` 改为本机端口。

使用独立 USB 转 TTL 时，选择 3.3 V 逻辑电平，TX 和 RX 交叉接线，并将 GND 共地。手动烧录时，按住 BOOT（GPIO0 拉低）复位 ESP-12F，再松开 BOOT 并上传。烧录完成后，在 BOOT 松开的状态下再次复位，使设备从 Flash 启动。

## 首次配网

1. 将电脑网口与 W5500 直连。把电脑的有线 IPv4 临时设为 `192.168.200.10/24`，默认网关留空。
2. 打开 [配网页面](http://192.168.200.64/)，选择 2.4 GHz 热点并输入密码，再点击 **连接并保存**。开放热点可将密码留空。
3. 页面显示已连接热点后，将电脑的有线 IPv4 改回**自动获取 IP 和 DNS**。有线客户端会使用上游路由器分配的网关上网。

`192.168.200.64` 只用于本机管理。如果上游使用其他网段，切回 DHCP 后可临时恢复步骤 1 的有线地址，再访问配网页面。

查看 `115200` 串口日志可确认 W5500 是否读到版本 `0x04`、网口链路是否为 `up`，以及 Wi-Fi 是否关联成功。排查 ESP8266 的 ROM 启动模式时，可在复位前把串口监视器切到 `74880`。

## 许可证

[Apache License 2.0](LICENSE)
