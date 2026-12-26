#pragma once
#include "../net_health.h"
#include <iphlpapi.h>

namespace net::detail {
bool LinkLocal(const IN_ADDR& address);
bool PrivateIPv4(const IN_ADDR& address, unsigned prefix);
std::wstring IPv4Text(const IN_ADDR& address);
std::vector<uint8_t> ReadAdapters(ULONG family, ULONG extraFlags);
bool ExtractIPv4(const sockaddr* peer, int length, IN_ADDR& out);
bool UsableAdapter(const IP_ADAPTER_ADDRESSES& adapter);
bool HardwareInterface(const IP_ADAPTER_ADDRESSES& adapter);
const IN_ADDR* PreferredUnicastIPv4(const IP_ADAPTER_UNICAST_ADDRESS& entry);
}
