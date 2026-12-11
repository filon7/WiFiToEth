#include "bridge.h"

#include <string.h>

namespace {
constexpr size_t EthernetHeader = 14;
constexpr size_t ArpLength = 28;
constexpr size_t MacLength = 6;
constexpr size_t DhcpOptionsStart = 240;
constexpr uint16_t Arp = 0x0806;
constexpr uint16_t Ipv4 = 0x0800;
constexpr uint32_t ManagementIp = (uint32_t(ManagementAddress[0]) << 24) |
                                  (uint32_t(ManagementAddress[1]) << 16) |
                                  (uint32_t(ManagementAddress[2]) << 8) |
                                  ManagementAddress[3];
constexpr uint32_t ClientLifetime = 30 * 60 * 1000;
constexpr uint32_t RequestLifetime = 60 * 1000;

uint16_t read16(const uint8_t *p)
{
    return (uint16_t(p[0]) << 8) | p[1];
}

uint32_t read32(const uint8_t *p)
{
    return (uint32_t(read16(p)) << 16) | read16(p + 2);
}

void write16(uint8_t *p, uint16_t value)
{
    p[0] = value >> 8;
    p[1] = value;
}

void write32(uint8_t *p, uint32_t value)
{
    write16(p, value >> 16);
    write16(p + 2, value);
}

bool usableIp(uint32_t ip)
{
    return ip && ip != ManagementIp && (ip >> 24) < 224;
}

bool isArp(const uint8_t *arp, size_t size)
{
    return size >= ArpLength && read16(arp) == 1 && read16(arp + 2) == Ipv4 &&
           arp[4] == MacLength && arp[5] == 4 &&
           (read16(arp + 6) == 1 || read16(arp + 6) == 2);
}

size_t ipv4HeaderLength(const uint8_t *ip, size_t size)
{
    if (size < 20 || (ip[0] >> 4) != 4) {
        return 0;
    }
    const size_t header = 4 * (ip[0] & 15);
    const size_t total = read16(ip + 2);
    return header >= 20 && header <= total && total <= size ? header : 0;
}

void updateIpv4Checksum(uint8_t *ip, size_t headerLength)
{
    write16(ip + 10, 0);
    uint32_t sum = 0;
    for (size_t offset = 0; offset < headerLength; offset += 2) {
        sum += read16(ip + offset);
    }
    sum = (sum & 0xffff) + (sum >> 16);
    write16(ip + 10, ~(sum + (sum >> 16)));
}

struct Dhcp {
    uint8_t *udp = nullptr;
    uint8_t *payload = nullptr;
    size_t length = 0;
    size_t end = 0;
    bool clientId = false;
    uint8_t type = 0;
};

// Return true when the ports identify DHCP, even if the payload is invalid.
bool parseDhcp(uint8_t *ip, size_t header, uint16_t fromPort, uint16_t toPort, Dhcp &dhcp)
{
    const size_t ipLength = read16(ip + 2);
    if (ip[9] != 17 || (read16(ip + 6) & 0x1fff) || ipLength < header + 8) {
        return false;
    }
    auto *udp = ip + header;
    if (read16(udp) != fromPort || read16(udp + 2) != toPort) {
        return false;
    }
    const size_t udpLength = read16(udp + 4);
    if ((read16(ip + 6) & 0x2000) || udpLength < 8 + DhcpOptionsStart ||
        udpLength > ipLength - header) {
        return true;
    }
    auto *payload = udp + 8;
    if (payload[0] != (fromPort == 68 ? 1 : 2) || payload[1] != 1 ||
        payload[2] != MacLength || read32(payload + 236) != 0x63825363) {
        return true;
    }
    const size_t length = udpLength - 8;
    for (size_t offset = DhcpOptionsStart; offset < length;) {
        uint8_t option = payload[offset++];
        if (option == 0) {
            continue;
        }
        if (option == 255) {
            dhcp.udp = udp;
            dhcp.payload = payload;
            dhcp.length = length;
            dhcp.end = offset - 1;
            break;
        }
        if (offset == length) {
            break;
        }
        uint8_t valueLength = payload[offset++];
        if (valueLength > length - offset) {
            break;
        }
        dhcp.clientId |= option == 61 && valueLength > 0;
        if (option == 53 && valueLength == 1) {
            dhcp.type = payload[offset];
        }
        offset += valueLength;
    }
    return true;
}
}

void Ipv4Bridge::begin(const uint8_t *wifiMac)
{
    memcpy(wifiMac_, wifiMac, MacLength);
    reset();
}

void Ipv4Bridge::reset()
{
    for (auto &client : clients_) {
        client = {};
    }
    for (auto &request : requests_) {
        request = {};
    }
}

void Ipv4Bridge::learn(uint32_t ip, const uint8_t *mac, uint32_t now)
{
    if (!usableIp(ip) || (mac[0] & 1)) {
        return;
    }
    auto *oldest = &clients_[0];
    for (auto &client : clients_) {
        if (client.ip == ip) {
            oldest = &client;
            break;
        }
        if (!client.ip || (oldest->ip && now - client.seen > now - oldest->seen)) {
            oldest = &client;
        }
    }
    oldest->ip = ip;
    oldest->seen = now;
    memcpy(oldest->mac, mac, MacLength);
}

const uint8_t *Ipv4Bridge::find(uint32_t ip, uint32_t now) const
{
    for (const auto &client : clients_) {
        if (client.ip && client.ip == ip && now - client.seen < ClientLifetime) {
            return client.mac;
        }
    }
    return nullptr;
}

uint32_t Ipv4Bridge::recordRequest(uint32_t xid, const uint8_t *mac, uint32_t now)
{
    auto *oldest = &requests_[0];
    for (auto &request : requests_) {
        if (request.relayXid && request.clientXid == xid &&
            now - request.seen < RequestLifetime && memcmp(request.mac, mac, MacLength) == 0) {
            request.seen = now;
            return request.relayXid;
        }
        if (!request.relayXid || (oldest->relayXid && now - request.seen > now - oldest->seen)) {
            oldest = &request;
        }
    }
    if (++nextXid_ == 0) {
        ++nextXid_;
    }
    *oldest = {xid, nextXid_, now, {}};
    memcpy(oldest->mac, mac, MacLength);
    return nextXid_;
}

const Ipv4Bridge::DhcpRequest *Ipv4Bridge::findRequest(uint32_t xid, uint32_t now) const
{
    for (const auto &request : requests_) {
        if (request.relayXid && request.relayXid == xid && now - request.seen < RequestLifetime) {
            return &request;
        }
    }
    return nullptr;
}

Destination Ipv4Bridge::fromEthernet(uint8_t *frame, size_t &size, uint32_t now)
{
    if (size < EthernetHeader || size > EthernetFrameMax || (frame[6] & 1)) {
        return Destination::Drop;
    }
    auto *packet = frame + EthernetHeader;
    const size_t length = size - EthernetHeader;
    const uint16_t type = read16(frame + 12);
    if (type == Arp && isArp(packet, length)) {
        const uint32_t source = read32(packet + 14);
        if (source == ManagementIp) {
            return Destination::Drop;
        }
        if (read32(packet + 24) == ManagementIp) {
            return Destination::Management;
        }
        learn(source, frame + 6, now);
        memcpy(packet + 8, wifiMac_, MacLength);
    } else if (type == Ipv4) {
        const size_t header = ipv4HeaderLength(packet, length);
        if (!header || read32(packet + 12) == ManagementIp) {
            return Destination::Drop;
        }
        if (read32(packet + 16) == ManagementIp) {
            return Destination::Management;
        }
        learn(read32(packet + 12), frame + 6, now);
        Dhcp dhcp;
        if (parseDhcp(packet, header, 68, 67, dhcp)) {
            if (!dhcp.payload || memcmp(dhcp.payload + 28, frame + 6, MacLength) != 0) {
                return Destination::Drop;
            }
            if (!dhcp.clientId) {
                constexpr size_t AddedBytes = 9;
                const size_t payloadLength = dhcp.end + 1 + AddedBytes;
                const size_t udpLength = 8 + (payloadLength > dhcp.length ? payloadLength : dhcp.length);
                if (EthernetHeader + header + udpLength > EthernetFrameMax) {
                    return Destination::Drop;
                }
                auto *option = dhcp.payload + dhcp.end;
                option[0] = 61;
                option[1] = 7;
                option[2] = 1;
                memcpy(option + 3, frame + 6, MacLength);
                option[AddedBytes] = 255;
                write16(dhcp.udp + 4, udpLength);
                write16(packet + 2, header + udpLength);
                updateIpv4Checksum(packet, header);
                size = EthernetHeader + header + udpLength;
            }
            write32(dhcp.payload + 4, recordRequest(read32(dhcp.payload + 4), frame + 6, now));
            dhcp.payload[10] |= 0x80; // Ask the upstream DHCP server for a broadcast reply.
            memcpy(dhcp.payload + 28, wifiMac_, MacLength);
            write16(dhcp.udp + 6, 0); // Optional UDP checksum on IPv4.
        }
    } else {
        return Destination::Drop;
    }
    memcpy(frame + 6, wifiMac_, MacLength);
    return Destination::Wifi;
}

Destination Ipv4Bridge::fromWifi(uint8_t *frame, size_t size, uint32_t now)
{
    if (size < EthernetHeader || size > EthernetFrameMax ||
        memcmp(frame + 6, wifiMac_, MacLength) == 0) {
        return Destination::Drop;
    }
    auto *packet = frame + EthernetHeader;
    const size_t length = size - EthernetHeader;
    const uint16_t type = read16(frame + 12);
    const uint8_t *target = nullptr;
    if (type == Arp && isArp(packet, length)) {
        if (read32(packet + 14) == ManagementIp || read32(packet + 24) == ManagementIp) {
            return Destination::Drop;
        }
        if (!(frame[0] & 1)) {
            target = find(read32(packet + 24), now);
            if (target && read16(packet + 6) == 2) {
                memcpy(packet + 18, target, MacLength);
            }
        }
    } else if (type == Ipv4) {
        const size_t header = ipv4HeaderLength(packet, length);
        if (!header || read32(packet + 16) == ManagementIp) {
            return Destination::Drop;
        }
        Dhcp dhcp;
        if (parseDhcp(packet, header, 67, 68, dhcp)) {
            if (!dhcp.payload || memcmp(dhcp.payload + 28, wifiMac_, MacLength) != 0) {
                return Destination::Drop;
            }
            const auto *request = findRequest(read32(dhcp.payload + 4), now);
            if (!request) {
                return Destination::Drop;
            }
            write32(dhcp.payload + 4, request->clientXid);
            memcpy(dhcp.payload + 28, request->mac, MacLength);
            write16(dhcp.udp + 6, 0);
            if (dhcp.type == 5) {
                learn(read32(dhcp.payload + 16), request->mac, now);
            }
            target = request->mac;
        } else if (!(frame[0] & 1)) {
            target = find(read32(packet + 16), now);
        }
    } else {
        return Destination::Drop;
    }
    if (target) {
        memcpy(frame, target, MacLength);
    } else if (!(frame[0] & 1)) {
        return Destination::Drop;
    }
    return Destination::Ethernet;
}
