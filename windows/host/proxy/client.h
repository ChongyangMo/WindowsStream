#pragma once
#include "../../shared/proxy/transport.h"
#include "../config.h"

class HostProxyClient {
public:
    ~HostProxyClient() { Stop(); }
    void Start(const HostConfig& config);
    void Stop() { tasks_.Stop(); }
private:
    struct CidrRule {
        uint32_t network = 0;
        uint32_t mask = 0;
    };
    void Worker();
    std::wstring Host() const;
    bool TargetAddressAllowed(const sockaddr* addr, int addrLen) const;
    proxy::Tasks tasks_;
    std::wstring host_;
    std::string token_;
    uint16_t port_ = 7403;
    bool allowLoopback_ = false;
    std::vector<CidrRule> allowedNetworks_;
};
