#include <ext/doctest/doctest.h>
#include <lib/rrc/encode.hpp>
#include <lib/rrc/measurement.hpp>

#include <asn/rrc/ASN_RRC_MeasConfig.h>
#include <asn/rrc/ASN_RRC_MeasIdToAddMod.h>
#include <asn/rrc/ASN_RRC_MeasIdToAddModList.h>
#include <asn/rrc/ASN_RRC_MeasObjectNR.h>
#include <asn/rrc/ASN_RRC_MeasObjectToAddMod.h>
#include <asn/rrc/ASN_RRC_MeasObjectToAddModList.h>
#include <asn/rrc/ASN_RRC_RRCReconfiguration-IEs.h>
#include <asn/rrc/ASN_RRC_RRCReconfiguration.h>

using namespace rrc::measurement;

static bool Transfer(const Profile &gnb, Profile &ue, Target &request, Target target = {}, int previous = 0)
{
    auto &desc = asn_DEF_ASN_RRC_RRCReconfiguration;
    auto *msg = NewConfig(2, gnb, target, previous);
    auto bytes = rrc::encode::EncodeS(desc, msg);
    asn::Free(desc, msg);
    auto *decoded = rrc::encode::Decode<ASN_RRC_RRCReconfiguration>(desc, bytes);
    REQUIRE(decoded);
    bool accepted = ReadConfig(*decoded, ue, request);
    asn::Free(desc, decoded);
    return accepted;
}

TEST_CASE("lib/rrc/measurement: multiple objects and targeted CGI survive UPER encoding")
{
    Profile serving{{631680, 632640}, -97, 3, 256};
    Profile ue;
    Target target;
    CHECK_FALSE(Transfer(serving, ue, target, {1, 7}));
    REQUIRE(Transfer(serving, ue, target));
    CHECK_FALSE(target.isCgi());
    CHECK_EQ(ue.frequencies, serving.frequencies);
    CHECK_EQ(ue.objectId(632640), 2);
    CHECK_EQ(ue.objectId(632641), 0);
    CHECK_EQ(ue.timeToTriggerMs, 256);
    CHECK_EQ(ue.thresholdDbm, -97);
    CHECK_EQ(ue.hysteresisHalfDb, 3);

    REQUIRE(Transfer(serving, ue, target, {1, 7}));
    CHECK_EQ(target.measId(), 2);
    REQUIRE(Transfer(serving, ue, target, {2, 7}, 2));
    CHECK_EQ(target.measId(), 4);
    CHECK_EQ(target.pci, 7);
    CHECK_EQ(target.objectId, 2);
    CHECK_EQ(ue.frequencies, serving.frequencies);
    CHECK_FALSE(Transfer(serving, ue, target, {3, 7}));
}

TEST_CASE("lib/rrc/measurement: SSB spacing follows the frequency range")
{
    Profile profile{{2016666, 2016667, 2079427}};
    auto *msg = NewConfig(0, profile);
    auto *cfg = msg->criticalExtensions.choice.rrcReconfiguration->measConfig;
    auto objects = cfg->measObjectToAddModList->list.array;
    CHECK_EQ(*objects[0]->measObject.choice.measObjectNR->ssbSubcarrierSpacing, ASN_RRC_SubcarrierSpacing_kHz30);
    CHECK_EQ(*objects[1]->measObject.choice.measObjectNR->ssbSubcarrierSpacing, ASN_RRC_SubcarrierSpacing_kHz120);
    CHECK_EQ(*objects[2]->measObject.choice.measObjectNR->ssbSubcarrierSpacing, ASN_RRC_SubcarrierSpacing_kHz120);
    asn::Free(asn_DEF_ASN_RRC_RRCReconfiguration, msg);
    Profile ue;
    Target target;
    CHECK(Transfer(profile, ue, target));
    CHECK_EQ(ue.frequencies, profile.frequencies);
}

TEST_CASE("lib/rrc/measurement: unsupported configuration does not replace the active profile")
{
    Profile profile{{630000}};
    Target request;
    auto *msg = NewConfig(0, Profile{{640000}});
    auto *cfg = msg->criticalExtensions.choice.rrcReconfiguration->measConfig;
    cfg->measIdToAddModList->list.array[0]->measObjectId = 3;
    CHECK_FALSE(ReadConfig(*msg, profile, request));
    CHECK_EQ(profile.frequencies.front(), 630000);
    asn::Free(asn_DEF_ASN_RRC_RRCReconfiguration, msg);
    CHECK_FALSE(Profile{}.valid());
    profile.timeToTriggerMs = 55;
    CHECK_FALSE(profile.valid());
    profile.timeToTriggerMs = 40;
    CHECK(profile.valid());
    profile.frequencies.push_back(630000);
    CHECK_FALSE(profile.valid());
    profile.frequencies.back() = 3279166;
    CHECK_FALSE(profile.valid());
}

TEST_CASE("lib/rrc/measurement: UPER decoding respects the stack limit with all eight objects")
{
    Profile profile{{631680, 632640, 633600, 634560, 635520, 636480, 637440, 638400}};
    auto &desc = asn_DEF_ASN_RRC_RRCReconfiguration;
    auto *msg = NewConfig(0, profile);
    auto bytes = rrc::encode::EncodeS(desc, msg);
    asn::Free(desc, msg);
    REQUIRE_GT(bytes.length(), 0);

    // AddressSanitizer can move the decoder's locals to a fake stack. A valid
    // message should still fit the default limit and fail with a one-byte limit.
    auto *decoded = rrc::encode::Decode<ASN_RRC_RRCReconfiguration>(desc, bytes);
    REQUIRE(decoded);
    asn::Free(desc, decoded);
    asn_codec_ctx_t tiny{1};
    void *result = nullptr;
    auto status = uper_decode(&tiny, &desc, &result, bytes.data(), bytes.length(), 0, 0);
    CHECK_EQ(status.code, RC_FAIL);
    asn::Free(desc, result);
}

TEST_CASE("lib/rrc/measurement: A4 entry and exit require continuous time outside hysteresis")
{
    Profile profile{{631680}, -100, 2, 160};
    A4State state;
    CHECK_FALSE(state.update(profile, -99, 1000)); // exactly threshold + 1 dB
    CHECK_EQ(state.deadline, 0);
    CHECK_FALSE(state.update(profile, -98, 1010));
    CHECK_FALSE(state.update(profile, -99, 1120)); // cancels entry
    CHECK_FALSE(state.update(profile, -98, 1170));
    CHECK_FALSE(state.update(profile, -98, 1329));
    CHECK(state.update(profile, -98, 1330));
    CHECK_FALSE(state.update(profile, -90, 1500)); // r1
    CHECK_FALSE(state.update(profile, -102, 1510));
    CHECK_FALSE(state.update(profile, -101, 1600)); // cancels exit
    CHECK(state.inside);
    CHECK_FALSE(state.update(profile, -102, 1700));
    CHECK_FALSE(state.update(profile, -102, 1860));
    CHECK_FALSE(state.inside);
    profile.timeToTriggerMs = 0;
    CHECK(state.update(profile, -98, 1861));
}
