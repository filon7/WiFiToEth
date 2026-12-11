#include <Arduino.h>
#include <ESP8266WebServer.h>
#include <ESP8266WiFi.h>
#include <LittleFS.h>
#include <SPI.h>
#include <W5500lwIP.h>

#include <glue.h>
#include <lwip/netif.h>
#include <lwip/pbuf.h>
#include <netif/ethernet.h>
#include <user_interface.h>

#include "bridge.h"

extern "C" err_glue_t __real_esp2glue_ethernet_input(int index, void *frame);

// The radio SDK uses lwIP 1.4 underneath Arduino Core's separate lwIP 2 netif.
struct SdkNetif;
extern "C" SdkNetif *eagle_lwip_getif(int index);
extern "C" void setSdkNetifUp(SdkNetif *interface) asm("netif_set_up");

namespace {
constexpr uint8_t EthernetCs = 16;
constexpr uint8_t EthernetReset = 4;
constexpr uint8_t EthernetInt = 5;
constexpr uint16_t W5500VersionRegister = 0x0039;
constexpr uint8_t W5500Version = 0x04;
constexpr uint32_t EthernetSpiHz = 8000000;
constexpr uint32_t EthernetFallbackSpiHz = 1000000;
constexpr size_t MacLength = 6;
constexpr size_t WifiReceiveQueueSize = 4;
constexpr uint32_t RetryMs = 5000;
constexpr uint32_t ConnectionTimeoutMs = 25000;
constexpr char ConfigPath[] = "/wifi.cfg";
constexpr char TempConfigPath[] = "/wifi.tmp";

const IPAddress managementIp(ManagementAddress[0], ManagementAddress[1],
                             ManagementAddress[2], ManagementAddress[3]);
Wiznet5500lwIP ethernet(EthernetCs, SPI);
ESP8266WebServer webServer(managementIp, 80);
Ipv4Bridge bridge;
bool ethernetReady = false;
netif *wifiInterface = nullptr;
uint8_t wiredFrame[EthernetFrameMax];
pbuf *wifiFrames[WifiReceiveQueueSize]{};
size_t wifiFrameCount = 0;
bool wifiAssociated = false;
bool filesystemReady = false;
bool wifiEventConnected = false;
bool wifiEventDisconnected = false;
WiFiEventHandler connectedHandler;
WiFiEventHandler disconnectedHandler;

struct Credentials {
    char ssid[33];
    char password[64];
};

Credentials saved{};
Credentials active{};
Credentials submitted{};
enum class WifiAction { None, Connect, Disconnect, Resume, Scan };
WifiAction wifiAction = WifiAction::None;
enum class ConnectionAttempt { None, NewSettings, Saved };
ConnectionAttempt connectionAttempt = ConnectionAttempt::None;
ConnectionAttempt failedAttempt = ConnectionAttempt::None;
bool manuallyDisconnected = false;
bool saveFailed = false;
uint32_t attemptStarted = 0;
uint32_t lastAttempt = 0;

uint8_t readW5500Version(uint32_t clock)
{
    SPI.beginTransaction(SPISettings(clock, MSBFIRST, SPI_MODE0));
    digitalWrite(EthernetCs, LOW);
    SPI.transfer16(W5500VersionRegister);
    SPI.transfer(0); // Common register block, read, variable length.
    const uint8_t version = SPI.transfer(0);
    digitalWrite(EthernetCs, HIGH);
    SPI.endTransaction();
    return version;
}

bool validCredentials(const Credentials &credentials)
{
    const size_t ssidLength = strnlen(credentials.ssid, sizeof credentials.ssid);
    const size_t passLength = strnlen(credentials.password, sizeof credentials.password);
    return ssidLength > 0 && ssidLength < sizeof credentials.ssid &&
           (passLength == 0 ||
            (passLength >= 8 && passLength < sizeof credentials.password));
}

void loadCredentials()
{
    auto file = LittleFS.open(ConfigPath, "r");
    if (file && file.size() == sizeof saved &&
        file.read(reinterpret_cast<uint8_t *>(&saved), sizeof saved) == sizeof saved &&
        validCredentials(saved)) {
        return;
    }
    saved = {};
}

bool saveCredentials()
{
    auto file = LittleFS.open(TempConfigPath, "w");
    if (!file) {
        return false;
    }
    const bool written = file.write(reinterpret_cast<const uint8_t *>(&active),
                                    sizeof active) == sizeof active;
    file.close();
    if (written && LittleFS.rename(TempConfigPath, ConfigPath)) {
        return true;
    }
    LittleFS.remove(TempConfigPath);
    return false;
}

void clearWifiFrames()
{
    for (size_t i = 0; i < wifiFrameCount; ++i) {
        pbuf_free(wifiFrames[i]);
    }
    wifiFrameCount = 0;
}

void findWifiInterface()
{
    for (auto *interface = netif_list; interface; interface = interface->next) {
        if (interface->name[0] == 's' && interface->name[1] == 't') {
            wifiInterface = interface;
            return;
        }
    }
    wifiInterface = nullptr;
}

void startConnection(const Credentials &credentials)
{
    wifiAssociated = false;
    wifiEventConnected = false;
    wifiEventDisconnected = false;
    bridge.reset();
    clearWifiFrames();
    wifi_station_disconnect();
    active = credentials;
    lastAttempt = millis();
    if (active.ssid[0]) {
        WiFi.begin(active.ssid, active.password, 0, nullptr, false);
        // Only wired clients obtain leases. The station forwards Ethernet frames.
        wifi_station_dhcpc_stop();
        wifi_station_connect();
    }
}

void serviceWifi()
{
    const bool scanning = WiFi.scanComplete() == WIFI_SCAN_RUNNING;
    if (wifiAction != WifiAction::None && !scanning) {
        const auto action = wifiAction;
        wifiAction = WifiAction::None;
        if (action == WifiAction::Scan) {
            WiFi.scanNetworks(true);
            return;
        }
        failedAttempt = ConnectionAttempt::None;
        saveFailed = false;
        manuallyDisconnected = action == WifiAction::Disconnect;
        if (manuallyDisconnected) {
            connectionAttempt = ConnectionAttempt::None;
            startConnection({});
            WiFi.scanNetworks(true);
        } else {
            const bool newSettings = action == WifiAction::Connect;
            connectionAttempt = newSettings ? ConnectionAttempt::NewSettings : ConnectionAttempt::Saved;
            attemptStarted = millis();
            startConnection(newSettings ? submitted : saved);
        }
        return;
    }
    if (wifiEventDisconnected) {
        wifiEventDisconnected = false;
        wifiAssociated = false;
        bridge.reset();
        clearWifiFrames();
    }
    if (wifiEventConnected) {
        wifiEventConnected = false;
        findWifiInterface();
        auto *sdkInterface = eagle_lwip_getif(STATION_IF);
        wifiAssociated = !manuallyDisconnected && wifiInterface && sdkInterface;
        bridge.reset();
        if (wifiAssociated) {
            // Association with the STA DHCP client disabled can leave the
            // SDK's link flag clear. Its raw Ethernet TX checks that flag.
            setSdkNetifUp(sdkInterface);
            Serial.println(F("Wi-Fi associated"));
            WiFi.scanDelete();
            if (connectionAttempt == ConnectionAttempt::NewSettings) {
                saveFailed = !filesystemReady || !saveCredentials();
                if (!saveFailed) {
                    saved = active;
                }
            }
            connectionAttempt = ConnectionAttempt::None;
            if (failedAttempt == ConnectionAttempt::Saved) {
                failedAttempt = ConnectionAttempt::None;
            }
        }
    }
    if (connectionAttempt != ConnectionAttempt::None && millis() - attemptStarted >= ConnectionTimeoutMs) {
        failedAttempt = connectionAttempt;
        connectionAttempt = ConnectionAttempt::None;
        Serial.println(F("Wi-Fi connection timed out"));
        if (failedAttempt == ConnectionAttempt::NewSettings) {
            startConnection(saved);
        }
    } else if (!manuallyDisconnected && !wifiAssociated && !scanning &&
               active.ssid[0] && millis() - lastAttempt >= RetryMs) {
        lastAttempt = millis();
        wifi_station_connect();
    }
}

bool connectionPending()
{
    return connectionAttempt != ConnectionAttempt::None ||
           wifiAction == WifiAction::Connect || wifiAction == WifiAction::Resume;
}

String escapeHtml(const String &value)
{
    String escaped;
    escaped.reserve(value.length());
    for (size_t i = 0; i < value.length(); ++i) {
        switch (value[i]) {
        case '&': escaped += F("&amp;"); break;
        case '<': escaped += F("&lt;"); break;
        case '>': escaped += F("&gt;"); break;
        case '"': escaped += F("&quot;"); break;
        case '\'': escaped += F("&#39;"); break;
        default: escaped += value[i]; break;
        }
    }
    return escaped;
}

void showPage()
{
    const int networks = wifiAssociated ? 0 : WiFi.scanComplete();
    const bool connecting = connectionPending();
    const bool retryingSaved = !wifiAssociated && failedAttempt == ConnectionAttempt::Saved;
    String html;
    html.reserve(1400);
    html += F("<!doctype html><html lang='zh'><meta charset='utf-8'>"
              "<meta name='viewport' content='width=device-width,initial-scale=1'>"
              "<title>Wi-Fi 转以太网</title>");
    if (connecting || retryingSaved || networks == WIFI_SCAN_RUNNING) {
        html += F("<meta http-equiv='refresh' content='3'>");
    }
    html += F("<style>body{font:16px system-ui,sans-serif;margin:2rem auto;padding:0 1rem;"
              "max-width:32rem}label,input,select{display:block}input,select,button{font:inherit;"
              "padding:.5rem;margin:.35rem 0 1rem}input,select{max-width:90%}"
              "</style><h1>Wi-Fi 配置</h1>");
    if (wifiAssociated) {
        html += F("<p>已连接热点：");
        html += escapeHtml(WiFi.SSID());
        html += '(';
        html += WiFi.BSSIDstr();
        html += F(")</p>");
    }
    if (connecting) {
        html += F("<p>正在连接热点…</p>");
    } else if (manuallyDisconnected) {
        html += F("<p>已手动断开，等待手动连接。</p>");
    } else if (failedAttempt == ConnectionAttempt::NewSettings) {
        html += F("<p>新热点连接失败，已恢复之前保存的设置。</p>");
    } else if (retryingSaved) {
        html += F("<p>连接已保存的热点超时，正在重试。</p>");
    } else if (saveFailed) {
        html += F("<p>热点设置写入失败。</p>");
    } else if (!wifiAssociated && active.ssid[0]) {
        html += F("<p>热点未连接，正在重试。</p>");
    } else if (!wifiAssociated) {
        html += F("<p>请输入 2.4 GHz 热点信息。</p>");
    }
    if (wifiAssociated || (!manuallyDisconnected && active.ssid[0])) {
        html += F("<form method='post' action='/wifi/disconnect'><button>断开连接</button></form>");
    }
    if (!wifiAssociated && !connecting && !retryingSaved) {
        if (saved.ssid[0]) {
            html += F("<form method='post' action='/wifi/resume'><button>连接已保存的热点 SSID(");
            html += escapeHtml(saved.ssid);
            html += F(")</button></form>");
        }
        html += F("<form method='post' action='/wifi/scan'><button>刷新热点列表</button></form>");
        if (networks == WIFI_SCAN_RUNNING) {
            html += F("<p>正在扫描附近的 2.4 GHz 热点…</p>");
        } else {
            if (networks == 0) {
                html += F("<p>未发现热点。</p>");
            }
            html += F("<form method='post' action='/wifi'>");
            if (networks > 0) {
                html += F("<label>可连接热点<select onchange='this.form.elements.ssid.value=this.value'>"
                          "<option value=''>请选择热点</option>");
                for (int i = 0; i < networks && i < 30; ++i) {
                    const String ssid = escapeHtml(WiFi.SSID(i));
                    if (ssid.isEmpty()) {
                        continue;
                    }
                    html += F("<option value='");
                    html += ssid;
                    html += F("'>");
                    html += ssid;
                    html += F(" (");
                    html += String(WiFi.RSSI(i));
                    html += F(" dBm)</option>");
                }
                html += F("</select></label>");
            }
            html += F("<label>SSID<input name='ssid' maxlength='32' required></label><label>密码"
                      "<input name='password' type='password' maxlength='63' autocomplete='new-password'>"
                      "</label><p>开放热点可留空密码。</p><button>连接并保存</button></form>");
        }
    }
    html += F("</html>");
    webServer.sendHeader(F("Cache-Control"), F("no-store"));
    webServer.send(200, "text/html; charset=utf-8", html);
}

void requestWifiAction(WifiAction action)
{
    wifiAction = action;
    webServer.sendHeader("Location", "/");
    webServer.send(303);
}

void submitSettings()
{
    const String ssid = webServer.arg("ssid");
    const String password = webServer.arg("password");
    Credentials credentials{};
    if (ssid.length() >= sizeof credentials.ssid ||
        password.length() >= sizeof credentials.password ||
        ssid.length() != strlen(ssid.c_str()) || password.length() != strlen(password.c_str())) {
        webServer.send(400, "text/plain; charset=utf-8", "SSID 或密码长度无效");
        return;
    }
    memcpy(credentials.ssid, ssid.c_str(), ssid.length());
    memcpy(credentials.password, password.c_str(), password.length());
    if (!validCredentials(credentials)) {
        webServer.send(400, "text/plain; charset=utf-8", "请输入 SSID 和有效的热点密码");
        return;
    }
    submitted = credentials;
    requestWifiAction(WifiAction::Connect);
}
err_t receiveEthernet(pbuf *packet, netif *interface)
{
    size_t length = packet->tot_len;
    if (length <= sizeof wiredFrame &&
        pbuf_copy_partial(packet, wiredFrame, length, 0) == length) {
        const auto destination = bridge.fromEthernet(wiredFrame, length, millis());
        if (destination == Destination::Management) {
            return ethernet_input(packet, interface);
        }
        if (destination == Destination::Wifi && wifiAssociated && wifiInterface->linkoutput) {
            auto *outgoing = pbuf_alloc(PBUF_RAW_TX, length, PBUF_RAM);
            if (outgoing) {
                if (pbuf_take(outgoing, wiredFrame, length) == ERR_OK) {
                    wifiInterface->linkoutput(wifiInterface, outgoing);
                }
                pbuf_free(outgoing);
            }
        }
    }
    pbuf_free(packet);
    return ERR_OK;
}

__attribute__((noinline)) void receiveWifi(pbuf *packet)
{
    const uint16_t length = packet->tot_len;
    if (wifiAssociated && wifiFrameCount < WifiReceiveQueueSize && length <= EthernetFrameMax) {
        auto *outgoing = pbuf_alloc(PBUF_RAW, length, PBUF_RAM);
        if (outgoing) {
            if (pbuf_copy(outgoing, packet) == ERR_OK &&
                bridge.fromWifi(static_cast<uint8_t *>(outgoing->payload), length, millis()) ==
                    Destination::Ethernet) {
                wifiFrames[wifiFrameCount++] = outgoing;
            } else {
                pbuf_free(outgoing);
            }
        }
    }
    pbuf_free(packet);
}
}

// Keep the SDK-to-lwIP wrapper in IRAM so the SDK call stays an indirect
// long call. W5500 uses receiveEthernet directly as its netif callback.
extern "C" err_glue_t IRAM_ATTR __wrap_esp2glue_ethernet_input(int index, void *frame)
{
    if (index != STATION_IF) {
        return __real_esp2glue_ethernet_input(index, frame);
    }
    receiveWifi(static_cast<pbuf *>(frame));
    return GLUE_ERR_OK;
}

void setup()
{
    Serial.begin(115200);
    Serial.println(F("\nWiFiToEth: starting"));
    WiFi.persistent(false);
    Serial.println(F("WiFiToEth: enabling Wi-Fi station"));
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(false);
    wifi_station_set_auto_connect(false);
    wifi_station_disconnect();
    wifi_station_dhcpc_stop();
    connectedHandler = WiFi.onStationModeConnected([](const WiFiEventStationModeConnected &) {
        wifiEventConnected = true;
    });
    disconnectedHandler = WiFi.onStationModeDisconnected([](const WiFiEventStationModeDisconnected &) {
        wifiEventConnected = false;
        wifiEventDisconnected = true;
    });

    uint8_t wifiMac[MacLength];
    WiFi.macAddress(wifiMac);
    bridge.begin(wifiMac);
    findWifiInterface();
    uint8_t ethernetMac[MacLength];
    memcpy(ethernetMac, wifiMac, MacLength);
    ethernetMac[0] = (ethernetMac[0] & 0xfe) | 0x02;
    ethernetMac[5] ^= 1;

    Serial.println(F("WiFiToEth: probing W5500"));
    digitalWrite(EthernetCs, HIGH);
    pinMode(EthernetCs, OUTPUT);
    pinMode(EthernetReset, OUTPUT);
    pinMode(EthernetInt, INPUT);
    digitalWrite(EthernetReset, LOW);
    SPI.begin();
    delay(2);
    digitalWrite(EthernetReset, HIGH);
    delay(60);
    uint32_t spiClock = EthernetSpiHz;
    uint8_t version = readW5500Version(spiClock);
    if (version != W5500Version) {
        Serial.printf_P(PSTR("W5500: version 0x%02X at 8 MHz, trying 1 MHz\r\n"), version);
        spiClock = EthernetFallbackSpiHz;
        version = readW5500Version(spiClock);
    }
    Serial.printf_P(PSTR("W5500: version 0x%02X at %lu Hz\r\n"),
                    version, static_cast<unsigned long>(spiClock));
    if (version != W5500Version) {
        Serial.println(F("W5500 SPI probe failed (expected 0x04)"));
        return;
    }
    if (!ethernet.config(managementIp, IPAddress(0, 0, 0, 0), IPAddress(255, 255, 255, 0)) ||
        !ethernet.begin(ethernetMac)) {
        Serial.println(F("W5500 initialization failed"));
        return;
    }
    // The driver's getter exposes a read-only view of its mutable netif.
    auto *wiredInterface = const_cast<netif *>(ethernet.getNetIf());
    wiredInterface->input = receiveEthernet;
    ethernetReady = true;
    webServer.on("/", HTTP_GET, showPage);
    webServer.on("/wifi", HTTP_POST, submitSettings);
    webServer.on("/wifi/disconnect", HTTP_POST, [] {
        requestWifiAction(WifiAction::Disconnect);
    });
    webServer.on("/wifi/resume", HTTP_POST, [] {
        if (saved.ssid[0]) {
            requestWifiAction(WifiAction::Resume);
        } else {
            webServer.send(409, "text/plain; charset=utf-8", "没有已保存的热点");
        }
    });
    webServer.on("/wifi/scan", HTTP_POST, [] {
        if (!wifiAssociated && !connectionPending()) {
            requestWifiAction(WifiAction::Scan);
        } else {
            webServer.send(409, "text/plain; charset=utf-8", "请先断开热点连接");
        }
    });
    webServer.begin();
    Serial.print(F("Ethernet management IP: "));
    Serial.println(managementIp);

    Serial.println(F("WiFiToEth: loading saved Wi-Fi settings"));
    filesystemReady = LittleFS.begin();
    if (filesystemReady) {
        loadCredentials();
        if (saved.ssid[0]) {
            startConnection(saved);
            return;
        }
    }
    WiFi.scanNetworks(true);
}

void loop()
{
    if (!ethernetReady) {
        delay(5000);
        Serial.println(F("W5500 unavailable; see initialization log, then reset to retry"));
        return;
    }
    static uint32_t lastLinkCheck = 0;
    static int lastLink = -1;
    if (lastLink < 0 || millis() - lastLinkCheck >= 1000) {
        lastLinkCheck = millis();
        const int link = ethernet.isLinked();
        if (link != lastLink) {
            lastLink = link;
            Serial.println(link ? F("W5500 Ethernet link: up") : F("W5500 Ethernet link: down"));
        }
    }
    serviceWifi();
    const bool linked = wifiFrameCount && ethernet.isLinked();
    for (size_t i = 0; i < wifiFrameCount; ++i) {
        const auto *frame = wifiFrames[i];
        if (linked) {
            ethernet.sendFrame(static_cast<const uint8_t *>(frame->payload), frame->tot_len);
        }
    }
    clearWifiFrames();
    webServer.handleClient();
    yield();
}
