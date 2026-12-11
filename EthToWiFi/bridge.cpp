#include "bridge.h"

#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <SPI.h>
#include <W5500lwIP.h>

#include <glue.h>
#include <lwip/netif.h>
#include <lwip/pbuf.h>
#include <netif/ethernet.h>
#include <user_interface.h>

extern "C" err_glue_t __real_esp2glue_ethernet_input(int index, void *frame);
extern "C" void *__real_ieee80211_decap(void *buffer, const uint8_t *header,
                                       unsigned length, unsigned headerLength);

// The radio SDK has a separate lwIP 1.4 netif behind Arduino's lwIP 2 netif.
struct SdkNetif;
extern "C" SdkNetif *eagle_lwip_getif(int index);
extern "C" void setSdkNetifUp(SdkNetif *interface) asm("netif_set_up");

namespace {
#if !defined(NONOSDK22x_190703)
#error Verify the SoftAP receive buffer layout before changing the Non-OS SDK.
#endif

// Prefixes of the receive descriptors used by this SDK's ieee80211_decap.
struct SdkRxSegment {
    uint32_t reserved;
    uint8_t *payload;
};

struct SdkRxBuffer {
    uint32_t reserved;
    const SdkRxSegment *segment;
    uint8_t metadata[14];
    uint16_t length;
};

static_assert(offsetof(SdkRxSegment, payload) == 4 && offsetof(SdkRxBuffer, length) == 22,
              "Unexpected SDK RX buffer layout");

constexpr uint8_t EthernetCs = 16;
constexpr uint8_t EthernetReset = 4;
constexpr uint16_t VersionRegister = 0x0039;
constexpr uint8_t W5500Version = 0x04;
constexpr uint16_t SocketStatusRegister = 0x0003;
constexpr uint8_t Socket0Registers = 0x08;
constexpr uint8_t SocketMacRaw = 0x42;
constexpr uint32_t EthernetProbeIntervalMs = 1000;
constexpr size_t HeaderLength = 14;
constexpr size_t MaxFrameLength = 1514;
constexpr size_t MacLength = 6;
constexpr size_t WifiQueueSize = 4;
constexpr uint32_t DestinationLifetimeMs = 1000;
constexpr uint8_t EmptyMac[MacLength]{};

struct RxDestination {
    const uint8_t *frame;
    uint32_t storedAt;
    uint8_t mac[MacLength];
};

Wiznet5500 ethernet(EthernetCs, SPI);
netif managementInterface{};
netif *apInterface = nullptr;
bool ethernetReady = false;
bool managementReady = false;
bool managementActive = false;
uint8_t bridgeMac[MacLength]{};
uint8_t stations[EthToWifi::MaxStations][MacLength]{};
WiFiEventHandler stationConnected;
WiFiEventHandler stationDisconnected;
uint8_t wiredFrame[MaxFrameLength];
pbuf *wifiFrames[WifiQueueSize]{};
size_t wifiQueueHead = 0;
size_t wifiQueueCount = 0;
uint32_t wifiDhcpDrops = 0;
RxDestination rxDestinations[8]{};
uint8_t capturedDestination[MacLength]{};
bool restoreCapturedDestination = false;

uint8_t readW5500Register(uint16_t address, uint8_t block = 0)
{
    SPI.beginTransaction(SPISettings(1000000, MSBFIRST, SPI_MODE0));
    digitalWrite(EthernetCs, LOW);
    SPI.transfer16(address);
    SPI.transfer(block);
    const uint8_t value = SPI.transfer(0);
    digitalWrite(EthernetCs, HIGH);
    SPI.endTransaction();
    return value;
}

bool ethernetSocketReady()
{
    if (ethernetReady) {
        const uint8_t status = readW5500Register(SocketStatusRegister, Socket0Registers);
        if (status != SocketMacRaw) {
            ethernetReady = false;
            Serial.printf_P(PSTR("W5500 MACRAW lost (Sn_SR=0x%02X)\r\n"),
                            static_cast<unsigned>(status));
        }
    }
    return ethernetReady;
}

uint16_t read16(const uint8_t *value)
{
    return (uint16_t(value[0]) << 8) | value[1];
}

const uint8_t *dhcpPacket(const uint8_t *frame, size_t size)
{
    constexpr size_t UdpHeaderLength = 8;
    constexpr size_t BootpHeaderLength = 240;
    if (size < HeaderLength + 20 + UdpHeaderLength + BootpHeaderLength ||
        read16(frame + 12) != 0x0800) {
        return nullptr;
    }
    const auto *ip = frame + HeaderLength;
    const size_t ipHeaderLength = (ip[0] & 0x0f) * 4;
    const size_t ipLength = read16(ip + 2);
    if ((ip[0] >> 4) != 4 || ip[9] != 17 || ipHeaderLength < 20 ||
        (read16(ip + 6) & 0x3fff) || ipLength > size - HeaderLength ||
        ipLength < ipHeaderLength + UdpHeaderLength + BootpHeaderLength) {
        return nullptr;
    }
    const auto *udp = ip + ipHeaderLength;
    const auto source = read16(udp);
    const auto destination = read16(udp + 2);
    const auto udpLength = read16(udp + 4);
    if (!((source == 67 && destination == 68) || (source == 68 && destination == 67)) ||
        udpLength < UdpHeaderLength + BootpHeaderLength || udpLength > ipLength - ipHeaderLength) {
        return nullptr;
    }
    const auto *bootp = udp + UdpHeaderLength;
    constexpr uint8_t DhcpCookie[] = {99, 130, 83, 99};
    return memcmp(bootp + 236, DhcpCookie, sizeof DhcpCookie) == 0 ? bootp : nullptr;
}

void logDhcp(const uint8_t *frame, size_t size, const char *direction, err_t result)
{
    if (const auto *bootp = dhcpPacket(frame, size)) {
        Serial.printf_P(PSTR("DHCP %s xid=%02x%02x%02x%02x result=%d\r\n"),
                        direction, bootp[4], bootp[5], bootp[6], bootp[7], int(result));
    }
}

bool sameMac(const uint8_t *first, const uint8_t *second)
{
    return memcmp(first, second, MacLength) == 0;
}

bool isWifiStation(const uint8_t *mac)
{
    for (const auto &station : stations) {
        if (!sameMac(station, EmptyMac) && sameMac(station, mac)) {
            return true;
        }
    }
    return false;
}

bool isGroup(const uint8_t *mac)
{
    return mac[0] & 1;
}

bool canBridge(const uint8_t *frame, size_t size)
{
    constexpr uint8_t LinkLocalPrefix[] = {0x01, 0x80, 0xc2, 0, 0};
    return size >= HeaderLength && size <= MaxFrameLength &&
           !isGroup(frame + MacLength) && !sameMac(frame + MacLength, bridgeMac) &&
           !sameMac(frame + MacLength, EmptyMac) &&
           !(memcmp(frame, LinkLocalPrefix, sizeof LinkLocalPrefix) == 0 && frame[5] <= 0x0f) &&
           !(frame[12] == 0x88 && frame[13] == 0x8e); // EAPOL belongs to each link.
}

void admitWiredUnicast(void *decoded)
{
    SdkRxBuffer buffer;
    memcpy(&buffer, decoded, sizeof buffer);
    SdkRxSegment segment;
    memcpy(&segment, buffer.segment, sizeof segment);
    auto *frame = segment.payload;
    const auto now = millis();
    RxDestination *available = nullptr;
    for (auto &entry : rxDestinations) {
        if (entry.frame == frame || now - entry.storedAt >= DestinationLifetimeMs) {
            entry.frame = nullptr;
        }
        if (!entry.frame && !available) {
            available = &entry;
        }
    }
    if (available && canBridge(frame, buffer.length) && !isGroup(frame) &&
        !sameMac(frame, bridgeMac) && !isWifiStation(frame)) {
        // The SoftAP only delivers multicast or its own unicast to the SDK netif.
        available->frame = frame;
        available->storedAt = now;
        memcpy(available->mac, frame, MacLength);
        memcpy(frame, bridgeMac, MacLength);
    }
}

void captureApRx(int index, const char *data, size_t, int out, int success)
{
    if (index != SOFTAP_IF || out) {
        return;
    }
    restoreCapturedDestination = false;
    for (auto &entry : rxDestinations) {
        if (entry.frame == reinterpret_cast<const uint8_t *>(data)) {
            entry.frame = nullptr;
            if (success && millis() - entry.storedAt < DestinationLifetimeMs) {
                memcpy(capturedDestination, entry.mac, MacLength);
                restoreCapturedDestination = true;
            }
            break;
        }
    }
}

bool isManagementFrame(const uint8_t *frame, size_t size)
{
    using EthToWifi::ManagementAddress;
    if (!managementActive) {
        return false;
    }
    const auto *payload = frame + HeaderLength;
    if (size >= HeaderLength + 28 && frame[12] == 0x08 && frame[13] == 0x06) {
        return payload[0] == 0 && payload[1] == 1 && payload[2] == 0x08 &&
               payload[3] == 0 && payload[4] == MacLength && payload[5] == 4 &&
               (isGroup(frame) || sameMac(frame, bridgeMac)) &&
               memcmp(payload + 24, ManagementAddress, sizeof ManagementAddress) == 0;
    }
    return sameMac(frame, bridgeMac) && size >= HeaderLength + 20 &&
           frame[12] == 0x08 && frame[13] == 0x00 &&
           memcmp(payload + 16, ManagementAddress, sizeof ManagementAddress) == 0;
}

err_t sendWired(const uint8_t *frame, uint16_t size)
{
    if (!ethernetSocketReady()) {
        return ERR_IF;
    }
    if (!ethernet.isLinked()) {
        return ERR_CONN;
    }
    return ethernet.sendFrame(frame, size) == size ? ERR_OK : ERR_IF;
}

err_t sendWifi(const uint8_t *frame, uint16_t size)
{
    if (!apInterface) {
        return ERR_IF;
    }
    // The SDK needs TX headroom and may hold its own reference until TX completes.
    auto *packet = pbuf_alloc(PBUF_RAW_TX, size, PBUF_RAM);
    if (!packet) {
        return ERR_MEM;
    }
    const err_t copied = pbuf_take(packet, frame, size);
    const err_t sent = copied == ERR_OK ? apInterface->linkoutput(apInterface, packet) : copied;
    pbuf_free(packet);
    return sent;
}

err_t sendManagement(netif *, pbuf *packet)
{
    const uint16_t size = packet->tot_len;
    if (size < HeaderLength || size > MaxFrameLength) {
        return ERR_BUF;
    }
    auto *contiguous = packet;
    if (packet->len != size) {
        contiguous = pbuf_clone(PBUF_RAW, PBUF_RAM, packet);
        if (!contiguous) {
            return ERR_MEM;
        }
    }
    const auto *frame = static_cast<const uint8_t *>(contiguous->payload);
    err_t sent;
    if (isGroup(frame)) {
        const err_t wired = sendWired(frame, size);
        const err_t wifi = WiFi.softAPgetStationNum() ? sendWifi(frame, size) : ERR_IF;
        sent = wired == ERR_OK || wifi == ERR_OK ? ERR_OK : ERR_IF;
    } else {
        sent = isWifiStation(frame) ? sendWifi(frame, size) : sendWired(frame, size);
    }
    if (contiguous != packet) {
        pbuf_free(contiguous);
    }
    return sent;
}

err_t initManagement(netif *interface)
{
    interface->name[0] = 'b';
    interface->name[1] = 'r';
    interface->hwaddr_len = MacLength;
    memcpy(interface->hwaddr, bridgeMac, MacLength);
    interface->mtu = MaxFrameLength - HeaderLength;
    interface->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_ETHERNET;
    NETIF_SET_CHECKSUM_CTRL(interface, NETIF_CHECKSUM_ENABLE_ALL);
    interface->output = etharp_output;
    interface->linkoutput = sendManagement;
    return ERR_OK;
}

void receiveManagement(pbuf *packet)
{
    if (managementInterface.input(packet, &managementInterface) != ERR_OK) {
        pbuf_free(packet);
    }
}

pbuf *popWifi()
{
    if (!wifiQueueCount) {
        return nullptr;
    }
    auto *packet = wifiFrames[wifiQueueHead];
    wifiQueueHead = (wifiQueueHead + 1) % WifiQueueSize;
    --wifiQueueCount;
    return packet;
}

__attribute__((noinline)) void queueWifi(pbuf *packet)
{
    auto *frame = static_cast<uint8_t *>(packet->payload);
    // The capture callback runs immediately before lwIP's copy of this frame.
    if (restoreCapturedDestination) {
        restoreCapturedDestination = false;
        if (packet->len >= HeaderLength && sameMac(frame, bridgeMac)) {
            memcpy(frame, capturedDestination, MacLength);
        }
    }
    // The SDK glue supplies one contiguous lwIP 2 buffer per received frame.
    if (!apInterface || packet->len != packet->tot_len ||
        wifiQueueCount == WifiQueueSize ||
        !canBridge(frame, packet->tot_len)) {
        if (dhcpPacket(frame, packet->len)) {
            ++wifiDhcpDrops;
        }
        pbuf_free(packet);
        return;
    }
    wifiFrames[(wifiQueueHead + wifiQueueCount) % WifiQueueSize] = packet;
    ++wifiQueueCount;
}

bool receiveWired()
{
    const uint16_t size = ethernet.readFrame(wiredFrame, sizeof wiredFrame);
    if (!canBridge(wiredFrame, size)) {
        logDhcp(wiredFrame, size, "eth->wifi", ERR_ARG);
        return size != 0;
    }
    if (isManagementFrame(wiredFrame, size)) {
        if (auto *packet = pbuf_alloc(PBUF_RAW, size, PBUF_RAM)) {
            if (pbuf_take(packet, wiredFrame, size) == ERR_OK) {
                receiveManagement(packet);
            } else {
                pbuf_free(packet);
            }
        }
    } else if (isWifiStation(wiredFrame) ||
               (isGroup(wiredFrame) && WiFi.softAPgetStationNum())) {
        logDhcp(wiredFrame, size, "eth->wifi", sendWifi(wiredFrame, size));
    } else {
        logDhcp(wiredFrame, size, "eth->wifi", ERR_RTE);
    }
    return true;
}
}

extern "C" void *__wrap_ieee80211_decap(void *buffer, const uint8_t *header,
                                      unsigned length, unsigned headerLength)
{
    const bool fromStation = apInterface && length >= 2 && (header[1] & 3) == 1;
    auto *decoded = __real_ieee80211_decap(buffer, header, length, headerLength);
    if (fromStation && decoded) {
        // Only queue frames after the SDK has applied its security and RX checks.
        admitWiredUnicast(decoded);
    }
    return decoded;
}

// Keep the wrapper in IRAM, as in the STA firmware's SDK receive hook.
extern "C" err_glue_t IRAM_ATTR __wrap_esp2glue_ethernet_input(int index, void *frame)
{
    if (index != SOFTAP_IF) {
        return __real_esp2glue_ethernet_input(index, frame);
    }
    queueWifi(static_cast<pbuf *>(frame));
    return GLUE_ERR_OK;
}

namespace EthToWifi {
void beginBridge(const uint8_t *mac)
{
    memcpy(bridgeMac, mac, sizeof bridgeMac);
    phy_capture = captureApRx;
    stationConnected = WiFi.onSoftAPModeStationConnected([](const WiFiEventSoftAPModeStationConnected &event) {
        if (isWifiStation(event.mac)) {
            return;
        }
        for (auto &station : stations) {
            if (sameMac(station, EmptyMac)) {
                memcpy(station, event.mac, MacLength);
                break;
            }
        }
    });
    stationDisconnected = WiFi.onSoftAPModeStationDisconnected([](const WiFiEventSoftAPModeStationDisconnected &event) {
        for (auto &station : stations) {
            if (sameMac(station, event.mac)) {
                memset(station, 0, MacLength);
                break;
            }
        }
    });

    digitalWrite(EthernetCs, HIGH);
    pinMode(EthernetCs, OUTPUT);
    pinMode(EthernetReset, OUTPUT);
    digitalWrite(EthernetReset, LOW);
    SPI.begin();
    delay(2);
    digitalWrite(EthernetReset, HIGH);
    delay(60);
    const uint8_t version = readW5500Register(VersionRegister);

    // Use the raw driver directly. LwipIntfDev::begin starts DHCP on an unnumbered netif.
    ethernetReady = version == W5500Version && ethernet.begin(bridgeMac);
    Serial.printf_P(PSTR("W5500 version: 0x%02X\r\n"), static_cast<unsigned>(version));
    Serial.println(ethernetReady ? F("W5500 MACRAW ready") : F("W5500 initialization failed"));

    managementReady = netif_add(&managementInterface, IP4_ADDR_ANY4, IP4_ADDR_ANY4,
                                IP4_ADDR_ANY4, nullptr, initManagement, ethernet_input);
    if (managementReady) {
        netif_set_link_up(&managementInterface);
    }
}

bool startAccessPoint(const char *ssid, const char *password, uint8_t channel)
{
    apInterface = nullptr;
    if (!WiFi.mode(WIFI_OFF)) {
        return false;
    }
    memset(stations, 0, sizeof stations);
    memset(rxDestinations, 0, sizeof rxDestinations);
    restoreCapturedDestination = false;
    while (auto *packet = popWifi()) {
        pbuf_free(packet);
    }

    if (!WiFi.mode(WIFI_AP) || !WiFi.softAP(ssid, password, channel, false, MaxStations)) {
        WiFi.mode(WIFI_OFF);
        return false;
    }
    // softAP() starts the SDK DHCP server. The RX hook always bypasses that stack.
    wifi_softap_dhcps_stop();
    ip_info noAddress{};
    auto *sdkInterface = eagle_lwip_getif(SOFTAP_IF);
    if (!sdkInterface || wifi_softap_dhcps_status() != DHCP_STOPPED ||
        !wifi_set_ip_info(SOFTAP_IF, &noAddress) || WiFi.channel() != channel) {
        WiFi.mode(WIFI_OFF);
        return false;
    }
    setSdkNetifUp(sdkInterface);
    for (auto *interface = netif_list; interface; interface = interface->next) {
        if (interface->name[0] == 'a' && interface->name[1] == 'p' && interface->linkoutput) {
            netif_set_addr(interface, IP4_ADDR_ANY4, IP4_ADDR_ANY4, IP4_ADDR_ANY4);
            apInterface = interface;
            return true;
        }
    }
    WiFi.mode(WIFI_OFF);
    return false;
}

bool setManagementActive(bool active)
{
    if (!managementReady) {
        return false;
    }
    managementActive = active;
    if (active) {
        ip4_addr_t address, mask;
        IP4_ADDR(&address, ManagementAddress[0], ManagementAddress[1],
                 ManagementAddress[2], ManagementAddress[3]);
        IP4_ADDR(&mask, 255, 255, 255, 0);
        netif_set_addr(&managementInterface, &address, &mask, IP4_ADDR_ANY4);
        netif_set_up(&managementInterface);
    } else {
        netif_set_down(&managementInterface);
        netif_set_addr(&managementInterface, IP4_ADDR_ANY4, IP4_ADDR_ANY4, IP4_ADDR_ANY4);
    }
    return true;
}

void pollBridge()
{
    static int lastLink = -1;
    static uint32_t lastProbe = 0;
    const uint32_t now = millis();
    ethernetSocketReady();
    if (lastLink < 0 || now - lastProbe >= EthernetProbeIntervalMs) {
        lastProbe = now;
        // The W5500 can reboot independently and come back with its socket closed.
        if (!ethernetReady && readW5500Register(VersionRegister) == W5500Version) {
            ethernetReady = ethernet.begin(bridgeMac);
            if (ethernetReady) {
                Serial.println(F("W5500 MACRAW reopened"));
            }
        }
        if (wifiDhcpDrops) {
            const auto count = wifiDhcpDrops;
            wifiDhcpDrops = 0;
            Serial.printf_P(PSTR("DHCP wifi RX dropped: %lu\r\n"), static_cast<unsigned long>(count));
        }
        const int link = ethernetReady && ethernet.isLinked();
        if (link != lastLink) {
            lastLink = link;
            Serial.println(link ? F("W5500 Ethernet link: up") : F("W5500 Ethernet link: down"));
        }
    }

    constexpr size_t MaxFramesPerPoll = 8;
    for (size_t i = 0; i < MaxFramesPerPoll; ++i) {
        const bool wiredReceived = ethernetReady && receiveWired();
        if (auto *packet = popWifi()) {
            const auto *frame = static_cast<const uint8_t *>(packet->payload);
            if (isManagementFrame(frame, packet->tot_len)) {
                receiveManagement(packet);
                continue;
            }
            if (!sameMac(frame, bridgeMac) && !isWifiStation(frame)) {
                logDhcp(frame, packet->tot_len, "wifi->eth", sendWired(frame, packet->tot_len));
            } else {
                logDhcp(frame, packet->tot_len, "wifi->eth", ERR_RTE);
            }
            pbuf_free(packet);
        } else if (!wiredReceived) {
            break;
        }
    }
}
}
