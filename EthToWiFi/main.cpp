#include <Arduino.h>
#include <ESP8266WebServer.h>
#include <ESP8266WiFi.h>
#include <LittleFS.h>
#include <user_interface.h>

#include "bridge.h"

namespace {
constexpr uint8_t SetupButton = 0;
constexpr uint8_t SetupLed = 2;
constexpr uint32_t HoldMs = 3000;
constexpr uint32_t IdleMs = 5 * 60 * 1000;
constexpr uint32_t BlinkHalfPeriodMs = 500;
constexpr uint32_t ApplyDelayMs = 300;
constexpr uint8_t DefaultChannel = 6;
constexpr char ConfigPath[] = "/eth-to-wifi.cfg";
constexpr char TempConfigPath[] = "/eth-to-wifi.tmp";

struct ApConfig {
    char ssid[33];
    char password[64];
    uint8_t channel;
};

ESP8266WebServer webServer(IPAddress(EthToWifi::ManagementAddress), 80);
ApConfig activeConfig{};
ApConfig pendingConfig{};
const __FlashStringHelper *settingsMessage = nullptr;
bool filesystemReady = false;
bool apStarted = false;
bool applyPending = false;
uint32_t acceptedAt = 0;
bool managementActive = false;
uint32_t windowOpenedAt = 0;
uint32_t lastWebRequestAt = 0;

bool channelAllowed(uint8_t channel)
{
    wifi_country_t country{};
    if (wifi_get_country(&country) && country.schan && country.nchan) {
        return channel >= country.schan && channel <= 13 &&
               channel < country.schan + country.nchan;
    }
    return channel >= 1 && channel <= 11;
}

bool validConfig(const ApConfig &config)
{
    const size_t ssidLength = strnlen(config.ssid, sizeof config.ssid);
    const size_t passwordLength = strnlen(config.password, sizeof config.password);
    if (!ssidLength || ssidLength == sizeof config.ssid || passwordLength < 8 ||
        passwordLength == sizeof config.password || !channelAllowed(config.channel)) {
        return false;
    }
    for (size_t i = 0; i < ssidLength; ++i) {
        if (static_cast<uint8_t>(config.ssid[i]) < 0x20 || config.ssid[i] == 0x7f) {
            return false;
        }
    }
    for (size_t i = 0; i < passwordLength; ++i) {
        if (config.password[i] < ' ' || config.password[i] > '~') {
            return false;
        }
    }
    return true;
}

bool readConfig(const char *path, ApConfig &config)
{
    auto file = LittleFS.open(path, "r");
    return file && file.size() == sizeof config &&
           file.read(reinterpret_cast<uint8_t *>(&config), sizeof config) == sizeof config &&
           validConfig(config);
}

bool saveConfig(const ApConfig &config)
{
    auto file = LittleFS.open(TempConfigPath, "w");
    if (!file) {
        return false;
    }
    const bool written = file.write(reinterpret_cast<const uint8_t *>(&config),
                                    sizeof config) == sizeof config;
    file.close();
    ApConfig staged;
    if (written && readConfig(TempConfigPath, staged) &&
        memcmp(&config, &staged, sizeof config) == 0 &&
        LittleFS.rename(TempConfigPath, ConfigPath)) {
        return true;
    }
    LittleFS.remove(TempConfigPath);
    return false;
}

bool startAp(const ApConfig &config)
{
    const bool started = EthToWifi::startAccessPoint(config.ssid, config.password, config.channel);
    if (started) {
        Serial.printf_P(PSTR("SoftAP: %s (channel %u), DHCP off\r\n"),
                        config.ssid, static_cast<unsigned>(config.channel));
    } else {
        Serial.println(F("SoftAP initialization failed"));
    }
    return started;
}

void applySettings(uint32_t now)
{
    if (!applyPending || now - acceptedAt < ApplyDelayMs) {
        return;
    }
    applyPending = false;
    const bool changed = !apStarted || strcmp(activeConfig.ssid, pendingConfig.ssid) != 0 ||
                         strcmp(activeConfig.password, pendingConfig.password) != 0 ||
                         activeConfig.channel != pendingConfig.channel;
    const bool applied = !changed || startAp(pendingConfig);
    if (applied && saveConfig(pendingConfig)) {
        activeConfig = pendingConfig;
        apStarted = true;
        settingsMessage = F("热点设置已保存。");
        Serial.println(F("SoftAP settings saved"));
        return;
    }
    if (changed) {
        apStarted = startAp(activeConfig);
    }
    settingsMessage = apStarted ? F("应用或保存失败，正在使用上一套设置。")
                                : F("应用失败，热点未启动。请通过有线网页重试。");
    Serial.println(F("SoftAP settings update failed"));
}

String escapeHtml(const char *value)
{
    String escaped;
    for (; *value; ++value) {
        switch (*value) {
        case '&': escaped += F("&amp;"); break;
        case '<': escaped += F("&lt;"); break;
        case '>': escaped += F("&gt;"); break;
        case '"': escaped += F("&quot;"); break;
        case '\'': escaped += F("&#39;"); break;
        default: escaped += *value; break;
        }
    }
    return escaped;
}

void showPage()
{
    lastWebRequestAt = millis();
    String html;
    html.reserve(1500);
    html += F("<!doctype html><html lang='zh-CN'><meta charset='utf-8'>"
              "<meta name='viewport' content='width=device-width,initial-scale=1'>"
              "<title>热点配置</title><style>body{font:16px system-ui,sans-serif;"
              "max-width:30em;margin:2em auto;padding:0 1em}label,input,select{display:block}"
              "input,select,button{font:inherit;margin:.4em 0 1em;padding:.4em}</style>"
              "<h1>热点配置</h1>");
    if (settingsMessage) {
        html += F("<p>");
        html += settingsMessage;
        html += F("</p>");
    }
    html += F("<form method='post' action='/ap'><label>SSID<input name='ssid' required value='");
    html += escapeHtml(activeConfig.ssid);
    html += F("'></label><label>WPA2 密码<input type='password' name='password' "
              "minlength='8' maxlength='63' placeholder='留空沿用现有密码'></label>"
              "<label>信道<select name='channel'>");
    for (uint8_t channel = 1; channel <= 13; ++channel) {
        if (channelAllowed(channel)) {
            html += channel == activeConfig.channel ? F("<option selected>") : F("<option>");
            html += String(channel);
            html += F("</option>");
        }
    }
    html += F("</select></label><button>保存并应用</button></form>"
              "<p>修改热点设置后，无线客户端需要重新连接。</p>");
    webServer.sendHeader(F("Cache-Control"), F("no-store"));
    webServer.send(200, "text/html; charset=utf-8", html);
}

void submitSettings()
{
    lastWebRequestAt = millis();
    if (applyPending || !filesystemReady) {
        webServer.send(applyPending ? 409 : 503, "text/plain; charset=utf-8",
                       applyPending ? F("正在应用设置。") : F("配置存储不可用。"));
        return;
    }
    const String ssid = webServer.arg("ssid");
    const String password = webServer.arg("password");
    const String channel = webServer.arg("channel");
    const int channelNumber = channel.toInt();
    ApConfig candidate{};
    if (!ssid.length() || ssid.length() >= sizeof candidate.ssid ||
        ssid.length() != strlen(ssid.c_str()) || password.length() >= sizeof candidate.password ||
        password.length() != strlen(password.c_str()) || channelNumber < 1 ||
        channelNumber > 13 || channel != String(channelNumber)) {
        webServer.send(400, "text/plain; charset=utf-8", F("SSID、密码或信道无效。"));
        return;
    }
    memcpy(candidate.ssid, ssid.c_str(), ssid.length());
    if (password.length()) {
        memcpy(candidate.password, password.c_str(), password.length());
    } else {
        memcpy(candidate.password, activeConfig.password, sizeof candidate.password);
    }
    candidate.channel = channelNumber;
    if (!validConfig(candidate)) {
        webServer.send(400, "text/plain; charset=utf-8", F("SSID、密码或信道无效。"));
        return;
    }
    pendingConfig = candidate;
    webServer.send(202, "text/plain; charset=utf-8",
                   F("已收到设置。若无线连接断开，请重新连接热点，再打开配置页查看结果。"));
    acceptedAt = millis();
    applyPending = true;
}

void serviceManagement(uint32_t now)
{
    static bool buttonDown = false;
    static bool holdHandled = false;
    static uint32_t pressedAt = 0;
    if (digitalRead(SetupButton) == HIGH) {
        buttonDown = false;
        holdHandled = false;
    } else if (!buttonDown) {
        buttonDown = true;
        pressedAt = now;
    } else if (!holdHandled && now - pressedAt >= HoldMs) {
        holdHandled = true;
        if (!managementActive && EthToWifi::setManagementActive(true)) {
            webServer.begin();
            managementActive = true;
            lastWebRequestAt = windowOpenedAt = millis();
            now = windowOpenedAt;
            Serial.println(F("Management enabled: http://192.168.200.64/"));
        }
    }

    if (managementActive && now - lastWebRequestAt >= IdleMs) {
        webServer.client().abort();
        webServer.close();
        EthToWifi::setManagementActive(false);
        managementActive = false;
        Serial.println(F("Management disabled"));
    }
    const bool ledOn = managementActive && (now - windowOpenedAt) / BlinkHalfPeriodMs % 2 == 0;
    digitalWrite(SetupLed, ledOn ? LOW : HIGH);
    if (managementActive) {
        webServer.handleClient();
    }
}
}

void setup()
{
    digitalWrite(SetupLed, HIGH);
    pinMode(SetupLed, OUTPUT);
    pinMode(SetupButton, INPUT_PULLUP);
    Serial.begin(115200);
    Serial.println(F("\nEthToWiFi: starting"));

    WiFi.persistent(false);
    uint8_t mac[6];
    WiFi.softAPmacAddress(mac);
    EthToWifi::beginBridge(mac);
    ApConfig factory{{}, "Hi@nihao", DefaultChannel};
    snprintf_P(factory.ssid, sizeof factory.ssid, PSTR("ETW-%02X%02X%02X"),
               mac[3], mac[4], mac[5]);

    filesystemReady = LittleFS.begin();
    if (filesystemReady && readConfig(ConfigPath, activeConfig)) {
        apStarted = startAp(activeConfig);
    }
    if (!apStarted) {
        activeConfig = factory;
        apStarted = startAp(activeConfig);
    }

    webServer.on("/", HTTP_GET, showPage);
    webServer.on("/ap", HTTP_POST, submitSettings);
}

void loop()
{
    EthToWifi::pollBridge();
    serviceManagement(millis());
    applySettings(millis());
    yield();
}
