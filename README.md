# WiFiBridgeEthernet

[简体中文](README.zh-CN.md)

WiFiBridgeEthernet provides two firmware targets for the same ESP-12F and W5500 hardware. WiFiToEth is the default target.

| Firmware | Upstream connection | Serves | Measured download | Measured upload |
| --- | --- | --- | --- | --- |
| [WiFiToEth](#wifitoeth) | 2.4 GHz Wi-Fi access point | Wired devices | Up to 1.6 Mbps | Up to 1.3 Mbps |
| [EthToWiFi](#ethtowifi) | Router LAN port | Wireless devices | About 0.2 Mbps | About 0.1 Mbps |

Download and upload are from the client's perspective. Throughput is mainly limited by the ESP8266's processing performance. It can be sufficient for low-rate sensors that report small amounts of data periodically. For higher throughput, consider porting the firmware to an ESP32-series chip, such as an ESP32-C6 paired with a W5500 over SPI. [ESP-IDF Ethernet documentation](https://docs.espressif.com/projects/esp-idf/en/stable/esp32c6/api-reference/network/esp_eth.html)

## WiFiToEth

WiFiToEth brings network connectivity to Ethernet-only devices. The source is in [WiFiToEth](WiFiToEth/).

- **Wi-Fi to Ethernet.** The ESP-12F joins the upstream access point in station mode, and the W5500 sends and receives Ethernet frames in MACRAW mode. The IPv4 pseudo-bridge preserves client IP addresses and transport ports without adding an IP NAT layer. The upstream access point sees the ESP-12F station MAC address.
- **Upstream DHCP forwarding.** Ethernet clients obtain their IPv4 address, subnet mask, default gateway, and DNS settings from the upstream router.
- **Wired web setup.** Open [192.168.200.64](http://192.168.200.64/) to select a network from the scan results or enter an SSID and password manually. The page displays the connected network as `SSID(BSSID)`. After a manual disconnect, you can refresh the network list or reconnect using the saved credentials.
- **Saved settings and reconnect.** LittleFS stores the Wi-Fi settings. The device connects to the saved network on startup and retries after an unexpected disconnect. A manual disconnect pauses reconnect attempts until you start a new connection or reboot the device.

### First-time setup

1. Connect the computer's Ethernet port directly to the W5500. Temporarily set the computer's wired IPv4 address to `192.168.200.10/24` and leave the default gateway blank.
2. Open the [setup page](http://192.168.200.64/), select a 2.4 GHz Wi-Fi network, and enter its password. Click **连接并保存** (Connect and save). Leave the password blank for an open network.
3. Once the page shows the connected network, set the computer's Ethernet interface back to **obtain an IP address and DNS automatically**. The wired client uses the gateway provided by the upstream router.

If the upstream router uses a different subnet, temporarily restore the wired address from step 1 to reach the setup page again.

## EthToWiFi

Connect the W5500 to a LAN port on the upstream router, then join the module's 2.4 GHz Wi-Fi network. The router supplies IPv4 addresses, the gateway, and DNS, and sees each client's own MAC address. The W5500 negotiates link speed and duplex automatically. The source is in [EthToWiFi](EthToWiFi/).

### Access point setup

1. On first boot, join `ETW-XXXXXX`, where the suffix is the last six hexadecimal digits of the access point MAC. The default WPA2 password is `Hi@nihao`, the channel is 6, and up to four wireless clients can connect.
2. After boot, hold the GPIO0 BOOT button for 3 seconds. Once the GPIO2 LED blinks slowly, open the [setup page](http://192.168.200.64/) from either a wired or wireless client to set the SSID, password, and channel. Leave the password field blank to keep the existing password. After changing access point settings, reconnect wireless clients.
3. If the setup client is outside `192.168.200.0/24`, temporarily add `192.168.200.10/24` or set it as a static address with the gateway left blank. If the upstream LAN uses that subnet, reserve `192.168.200.64` for the module.
4. After five minutes without a setup page request, the module clears its management IP and turns off the LED. Bridging continues. Hold GPIO0 again to reopen setup. Release BOOT when powering on or resetting the board.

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

- **Build tool** PlatformIO with board profile `esp12e`. Both build environments are defined in [platformio.ini](platformio.ini).
- **Firmware framework** Espressif 8266 platform `4.2.1` and ESP8266 Arduino Core `3.1.2`.
- **Networking and storage** lwIP 2, the Arduino Core W5500 driver and `ESP8266WebServer`, and LittleFS for saved Wi-Fi settings.

## Build and Flash

Open the repository root in VS Code with PlatformIO, or run the commands below from that directory. Running `pio run` builds WiFiToEth.

```sh
pio run -e WiFiToEth
pio run -e WiFiToEth -t upload
pio device monitor -e WiFiToEth

pio run -e EthToWiFi
pio run -e EthToWiFi -t upload
pio device monitor -e EthToWiFi
```

The firmware images are `.pio/build/WiFiToEth/firmware.bin` and `.pio/build/EthToWiFi/firmware.bin`. The default serial port is `COM5` and the monitor speed is `115200` baud. Set `upload_port` and `monitor_port` in [platformio.ini](platformio.ini) to match your serial adapter. Keep the LittleFS partition when flashing to retain saved Wi-Fi settings.

With an external USB-to-TTL adapter, use 3.3 V logic, cross TX and RX, and connect the grounds. To enter the serial bootloader manually, hold BOOT (GPIO0 low), reset the ESP-12F, release BOOT, and upload the firmware. After flashing, reset the board again with BOOT released to run the firmware from flash.

At `115200` baud, the serial log reports the W5500 chip version (`0x04`), Ethernet link state, and Wi-Fi startup status. Switch the monitor to `74880` before resetting the board to read the ESP8266 ROM boot log.

## License

[Apache License 2.0](LICENSE)
