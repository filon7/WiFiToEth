#pragma once

#include <stddef.h>
#include <stdint.h>

constexpr size_t EthernetFrameMax = 1514;
constexpr uint8_t ManagementAddress[] = {192, 168, 200, 64};

enum class Destination {
    Drop,
    Management,
    Wifi,
    Ethernet,
};

class Ipv4Bridge {
public:
    void begin(const uint8_t *wifiMac);
    void reset();
    Destination fromEthernet(uint8_t *frame, size_t &size, uint32_t now);
    Destination fromWifi(uint8_t *frame, size_t size, uint32_t now);

private:
    struct Client {
        uint32_t ip;
        uint32_t seen;
        uint8_t mac[6];
    };
    struct DhcpRequest {
        uint32_t clientXid;
        uint32_t relayXid;
        uint32_t seen;
        uint8_t mac[6];
    };

    void learn(uint32_t ip, const uint8_t *mac, uint32_t now);
    const uint8_t *find(uint32_t ip, uint32_t now) const;
    uint32_t recordRequest(uint32_t xid, const uint8_t *mac, uint32_t now);
    const DhcpRequest *findRequest(uint32_t xid, uint32_t now) const;

    uint8_t wifiMac_[6]{};
    Client clients_[8]{};
    DhcpRequest requests_[8]{};
    uint32_t nextXid_ = 0;
};
