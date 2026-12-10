# WiFiToEth

[简体中文](README.zh-CN.md)

WiFiToEth uses an ESP-12F to join a 2.4 GHz Wi-Fi network and a W5500 to bring IPv4 connectivity to Ethernet-only devices.

## Features

- **Wi-Fi to Ethernet.** The ESP-12F joins the upstream access point in station mode, and the W5500 sends and receives Ethernet frames in MACRAW mode. The IPv4 pseudo-bridge preserves client IP addresses and transport ports without adding an IP NAT layer. The upstream access point sees the ESP-12F station MAC address.
- **Upstream DHCP forwarding.** Ethernet clients obtain their IPv4 address, subnet mask, default gateway, and DNS settings from the upstream router.
- **Wired web setup.** Open [192.168.200.64](http://192.168.200.64/) to select a network from the scan results or enter an SSID and password manually. The page displays the connected network as `SSID(BSSID)`. After a manual disconnect, you can refresh the network list or reconnect using the saved credentials.
- **Saved settings and reconnect.** LittleFS stores the Wi-Fi settings. The device connects to the saved network on startup and retries after an unexpected disconnect. A manual disconnect pauses reconnect attempts until you start a new connection or reboot the device.

## Hardware and Wiring

| Hardware | Role | Purchase link |
| --- | --- | --- |
| ESP-12F development board | ESP8266EX-based controller and Wi-Fi interface | [Tmall listing](https://detail.tmall.com/item.htm?id=610454990415&mi_id=0000XmsnGfm2OytfOEo1r1GWMnzwRxNauo8SKOkA49w26VM) |
| W5500 module | SPI-connected 10/100 Mbps Ethernet interface | [Taobao listing](https://item.taobao.com/item.htm?abbucket=7&id=650495592712&mi_id=0000Su3YKOnuukZByeheK77jSt14Si-hU-1tnlJHZ2q1CiM&ns=1&skuId=6207165007726) |

| ESP-12F | W5500 | Signal |
| --- | --- | --- |
| GPIO14 | SCLK | SPI clock |
| GPIO12 | MISO | Data from the W5500 |
| GPIO13 | MOSI | Data to the W5500 |
| **GPIO16** | **CS / SCSn** | Active-low SPI chip select |
| GPIO4 | RST / RSTn | W5500 reset |
| GPIO5 | INT / INTn | Optional connection. The firmware polls for received frames. |
| GND | GND | Common ground |

Use 3.3 V logic for the SPI signals and follow each board's power-input markings. [W5500 documentation](https://docs.wiznet.io/Product/Chip/Ethernet/W5500)

Keep GPIO15 pulled low during ESP8266 reset. With GPIO16 driving the W5500 chip select, leave it disconnected from the ESP-12F reset pin. [ESP8266 boot mode selection](https://docs.espressif.com/projects/esptool/en/latest/esp8266/advanced-topics/boot-mode-selection.html)

## Development Stack

- **Build tool** PlatformIO with environment `esp12f` and board profile `esp12e`. See [platformio.ini](platformio.ini).
- **Firmware framework** Espressif 8266 platform `4.2.1` and ESP8266 Arduino Core `3.1.2`.
- **Networking and storage** lwIP 2, the Arduino Core W5500 driver and `ESP8266WebServer`, and LittleFS for saved Wi-Fi settings.

## Build and Flash

Open this project in VS Code with PlatformIO, or run these commands from the repository root.

```sh
pio run -e esp12f
pio run -e esp12f -t upload
pio device monitor -e esp12f
```

The build produces `.pio/build/esp12f/firmware.bin`. The project defaults to `COM5` with a serial monitor speed of `115200` baud. Set `upload_port` and `monitor_port` in [platformio.ini](platformio.ini) to match your serial adapter.

With an external USB-to-TTL adapter, use 3.3 V logic, cross TX and RX, and connect the grounds. To enter the serial bootloader manually, hold BOOT (GPIO0 low), reset the ESP-12F, release BOOT, and upload the firmware. After flashing, reset the board again with BOOT released to run the firmware from flash.

## First-Time Setup

1. Connect the computer's Ethernet port directly to the W5500. Temporarily set the computer's wired IPv4 address to `192.168.200.10/24` and leave the default gateway blank.
2. Open the [setup page](http://192.168.200.64/), select a 2.4 GHz Wi-Fi network, and enter its password. Click **连接并保存** (Connect and save). Leave the password blank for an open network.
3. Once the page shows the connected network, set the computer's Ethernet interface back to **obtain an IP address and DNS automatically**. The wired client uses the gateway provided by the upstream router.

`192.168.200.64` is the management address. If the upstream router uses a different subnet, temporarily restore the wired address from step 1 to reach the setup page again.

At `115200` baud, the serial log reports the W5500 chip version (`0x04`), Ethernet link state, and Wi-Fi association. Switch the monitor to `74880` before resetting the board to read the ESP8266 ROM boot log.

## License

[Apache License 2.0](LICENSE)
