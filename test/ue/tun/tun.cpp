//
// This file is a part of UERANSIM project.
// Copyright (c) 2027 ALİ GÜNGÖR.
//
// https://github.com/aligungr/UERANSIM/
// See README, LICENSE, and CONTRIBUTING files for licensing details.
//

#include <fstream>
#include <string>

#include <unistd.h>

#include <ext/doctest/doctest.h>
#include <ue/tun/tun.hpp>

namespace
{

// Whether this process holds CAP_NET_ADMIN, which lets it create a TUN device.
bool HasNetAdmin()
{
    constexpr int CAP_NET_ADMIN_BIT = 12;

    std::ifstream status("/proc/self/status");
    std::string line;
    while (std::getline(status, line))
    {
        if (line.rfind("CapEff:", 0) == 0)
            return (std::stoull(line.substr(7), nullptr, 16) >> CAP_NET_ADMIN_BIT) & 1;
    }
    return false;
}

} // namespace

TEST_CASE("ue/tun: a UE that may not create the TUN device is told to run with sudo or CAP_NET_ADMIN")
{
    // With the capability the device would be created, and without /dev/net/tun the failure is not one of permission.
    if (HasNetAdmin() || access("/dev/net/tun", F_OK) != 0)
    {
        MESSAGE("skipped: this process may create TUN devices, or there is no /dev/net/tun");
        return;
    }

    std::string allocatedName, error;
    int fd = nr::ue::tun::TunAllocate("uesimtun", allocatedName, "", false, error);
    if (fd >= 0)
        close(fd);

    CHECK_LT(fd, 0);
    CHECK(allocatedName.empty());
    CHECK_NE(error.find("CAP_NET_ADMIN"), std::string::npos);
    // Root without the capability (a container started without it) gains nothing from sudo.
    if (geteuid() != 0)
        CHECK_NE(error.find("sudo"), std::string::npos);
}
