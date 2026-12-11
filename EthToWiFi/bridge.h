#pragma once

#include <stdint.h>

namespace EthToWifi {
constexpr uint8_t MaxStations = 4;
constexpr uint8_t ManagementAddress[] = {192, 168, 200, 64};

void beginBridge(const uint8_t *mac);
bool startAccessPoint(const char *ssid, const char *password, uint8_t channel);
bool setManagementActive(bool active);
void pollBridge();
}
