#pragma once

#include <cstdint>
#include <vector>

struct ASN_RRC_RRCReconfiguration;

namespace rrc::measurement
{
constexpr int MAX_OBJECTS = 8;
constexpr int MAX_CELLS = 8;

struct Profile
{
    std::vector<int> frequencies{};
    int thresholdDbm{-110};
    int hysteresisHalfDb{};
    int timeToTriggerMs{};

    bool valid() const;
    int objectId(int arfcn) const;
};

// Object IDs are one-based. Odd measIds are A4, even measIds are CGI.
struct Target
{
    int objectId{};
    int pci{-1};

    bool isCgi() const
    {
        return pci >= 0;
    }
    int measId() const
    {
        return 2 * objectId - (isCgi() ? 0 : 1);
    }
};

ASN_RRC_RRCReconfiguration *NewConfig(int tid, const Profile &profile, Target target = {}, int previousCgi = 0);
bool ReadConfig(const ASN_RRC_RRCReconfiguration &msg, Profile &profile, Target &target);

// A4 with zero frequency and cell offsets. Both entering and leaving must
// hold for the configured timeToTrigger (TS 38.331, 5.5.4.5).
struct A4State
{
    bool inside{};
    int64_t deadline{};

    bool update(const Profile &profile, int dbm, int64_t now);
};
} // namespace rrc::measurement
