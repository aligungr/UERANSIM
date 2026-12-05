//
// This file is a part of UERANSIM project.
// Copyright (c) 2027 ALİ GÜNGÖR.
//
// https://github.com/aligungr/UERANSIM/
// See README, LICENSE, and CONTRIBUTING files for licensing details.
//

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <ext/doctest/doctest.h>
#include <lib/nas/encode.hpp>
#include <lib/nas/msg.hpp>
#include <test/support/fake_amf.hpp>
#include <test/support/ue_nas_harness.hpp>
#include <ue/types.hpp>
#include <utils/octet_string.hpp>

using namespace nr::ue;

// Each test starts from a UE that has sent its initial registration request over an RRC connection, and so takes
// downlink NAS. This returns the request.
static std::unique_ptr<nas::RegistrationRequest> Register(UeNasHarness &ue)
{
    ue.selectCell();
    ue.connectionSetup();

    auto uplink = ue.takeUplinkNas();
    REQUIRE_EQ(uplink.size(), 1u);
    auto *request = dynamic_cast<nas::RegistrationRequest *>(uplink[0].get());
    REQUIRE(request != nullptr);
    uplink[0].release();
    return std::unique_ptr<nas::RegistrationRequest>{request};
}

static std::string NameOf(EMmState state)
{
    return ToJson(state).str();
}

static std::string NameOf(EMmSubState state)
{
    return ToJson(state).str();
}

// The cause of the single uplink NAS message, which has to be a 5GMM STATUS.
static nas::EMmCause TakeMmStatusCause(std::vector<std::unique_ptr<nas::NasMessage>> uplink)
{
    REQUIRE_EQ(uplink.size(), 1u);
    auto *status = dynamic_cast<nas::FiveGMmStatus *>(uplink[0].get());
    REQUIRE(status != nullptr);
    return status->mmCause.value;
}

static OctetString IdentityRequest(nas::EIdentityType type)
{
    nas::IdentityRequest request;
    request.identityType.value = type;

    OctetString pdu;
    nas::EncodeNasMessage(request, pdu);
    return pdu;
}

/* TS 24.501 §7: what the UE does with a downlink 5GMM message it cannot decode. */

TEST_CASE("ue/nas/mm/messaging: a downlink message too short to hold its message type is ignored")
{
    UeNasHarness ue;
    Register(ue);

    // §7.2.1
    ue.receive(OctetString::FromHex("7e00"));
    CHECK(ue.takeUplinkNas().empty());
}

TEST_CASE("ue/nas/mm/messaging: a downlink message of neither 5GMM nor 5GSM is ignored")
{
    UeNasHarness ue;
    Register(ue);

    ue.receive(OctetString::FromHex("0f0040"));
    CHECK(ue.takeUplinkNas().empty());
}

TEST_CASE("ue/nas/mm/messaging: a downlink 5GMM message of an unknown type is answered with cause #97")
{
    UeNasHarness ue;
    Register(ue);

    // §7.4: message type 0x40 is not defined.
    ue.receive(OctetString::FromHex("7e0040"));
    CHECK_EQ(TakeMmStatusCause(ue.takeUplinkNas()), nas::EMmCause::MESSAGE_TYPE_NON_EXISTENT_OR_NOT_IMPLEMENTED);
}

TEST_CASE("ue/nas/mm/messaging: a downlink 5GMM message of a type the UE does not take is answered with cause #97")
{
    UeNasHarness ue;
    FakeAmf amf{ue};
    amf.secure(*Register(ue));

    // §7.4: a REGISTRATION COMPLETE, which only the UE sends, protected as a network sends it after the security mode
    // command.
    amf.send(OctetString::FromHex("7e0043"));
    CHECK_EQ(TakeMmStatusCause(amf.takeUplinkNas()), nas::EMmCause::MESSAGE_TYPE_NON_EXISTENT_OR_NOT_IMPLEMENTED);
}

TEST_CASE("ue/nas/mm/messaging: a downlink 5GMM message without a mandatory IE is answered with cause #96")
{
    UeNasHarness ue;
    Register(ue);

    // §7.5.1: an IDENTITY REQUEST that ends before its identity type.
    ue.receive(OctetString::FromHex("7e005b"));
    CHECK_EQ(TakeMmStatusCause(ue.takeUplinkNas()), nas::EMmCause::INVALID_MANDATORY_INFORMATION);
}

TEST_CASE("ue/nas/mm/messaging: a downlink 5GMM message with an unknown comprehension required IE is answered with "
          "cause #96")
{
    UeNasHarness ue;
    Register(ue);

    // §7.5.1: an IDENTITY REQUEST for the SUCI, then an IE with IEI 0x05, which the 0000 in its upper bits marks as
    // comprehension required (TS 24.007 §11.2.4).
    ue.receive(OctetString::FromHex("7e005b01"
                                    "050100"));
    CHECK_EQ(TakeMmStatusCause(ue.takeUplinkNas()), nas::EMmCause::INVALID_MANDATORY_INFORMATION);
}

/* TS 24.501 §4.4.4.2: the downlink messages the UE takes without integrity protection. Until the network has
   established secure exchange of NAS messages on the connection, only the few it may have to send before security can
   be activated; after that, none. */

TEST_CASE("ue/nas/mm/messaging: before security mode control, an unprotected REGISTRATION ACCEPT is discarded")
{
    // With a PDU session to ask for, which the UE does as soon as it is registered.
    auto config = UeNasHarness::DefaultConfig();
    SessionConfig session{};
    session.type = nas::EPduSessionType::IPV4;
    session.apn = "internet";
    config.defaultSessions.push_back(session);

    UeNasHarness ue{std::move(config)};
    auto request = Register(ue);

    // A REGISTRATION ACCEPT ("3GPP access").
    auto accept = OctetString::FromHex("7e00420101");
    ue.receive(accept);
    CHECK(ue.takeUplinkNas().empty());
    CHECK_EQ(ue.mmSubState(), NameOf(EMmSubState::MM_REGISTERED_INITIATED_PS));

    // From a network that has authenticated the UE and taken security into use, the same accept registers it.
    FakeAmf amf{ue};
    amf.secure(*request);
    amf.send(accept);
    CHECK_EQ(ue.mmSubState(), NameOf(EMmSubState::MM_REGISTERED_NORMAL_SERVICE));

    auto uplink = amf.takeUplinkNas();
    REQUIRE_EQ(uplink.size(), 1u);
    CHECK(dynamic_cast<nas::UlNasTransport *>(uplink[0].get()) != nullptr);
}

TEST_CASE("ue/nas/mm/messaging: before security mode control, an unprotected IDENTITY REQUEST is answered only for "
          "the SUCI")
{
    UeNasHarness ue;
    Register(ue);

    for (auto type : {nas::EIdentityType::IMEI, nas::EIdentityType::IMEISV, nas::EIdentityType::GUTI,
                      nas::EIdentityType::TMSI})
    {
        INFO("identity type ", static_cast<int>(type));
        ue.receive(IdentityRequest(type));
        CHECK(ue.takeUplinkNas().empty());
    }

    ue.receive(IdentityRequest(nas::EIdentityType::SUCI));
    auto uplink = ue.takeUplinkNas();
    REQUIRE_EQ(uplink.size(), 1u);
    auto *response = dynamic_cast<nas::IdentityResponse *>(uplink[0].get());
    REQUIRE(response != nullptr);
    CHECK_EQ(response->mobileIdentity.type, nas::EIdentityType::SUCI);
}

TEST_CASE("ue/nas/mm/messaging: before security mode control, an unprotected REGISTRATION REJECT is taken unless its "
          "cause is one of those the UE takes only protected")
{
    UeNasHarness ue;
    Register(ue);

    // Cause #78, "PLMN not allowed to operate at the present UE location".
    ue.receive(OctetString::FromHex("7e00444e"));
    CHECK_EQ(ue.mmSubState(), NameOf(EMmSubState::MM_REGISTERED_INITIATED_PS));

    // Cause #11, "PLMN not allowed".
    ue.receive(OctetString::FromHex("7e00440b"));
    CHECK_NE(ue.mmSubState(), NameOf(EMmSubState::MM_REGISTERED_INITIATED_PS));
}

TEST_CASE("ue/nas/mm/messaging: after security mode control, an unprotected AUTHENTICATION REJECT is discarded")
{
    UeNasHarness ue;
    FakeAmf amf{ue};
    amf.secure(*Register(ue));

    auto reject = OctetString::FromHex("7e0058");
    ue.receive(reject);
    CHECK_EQ(ue.mmSubState(), NameOf(EMmSubState::MM_REGISTERED_INITIATED_PS));
    CHECK(amf.takeUplinkNas().empty());

    // Protected, it is taken, and the UE gives up registering.
    amf.send(reject);
    CHECK_EQ(ue.mmState(), NameOf(EMmState::MM_DEREGISTERED));
}

TEST_CASE("ue/nas/mm/messaging: after security mode control, an unprotected IDENTITY REQUEST is discarded, even for "
          "the SUCI")
{
    UeNasHarness ue;
    FakeAmf amf{ue};
    amf.secure(*Register(ue));

    ue.receive(IdentityRequest(nas::EIdentityType::SUCI));
    CHECK(amf.takeUplinkNas().empty());

    // Protected, it is answered.
    amf.send(IdentityRequest(nas::EIdentityType::SUCI));
    auto uplink = amf.takeUplinkNas();
    REQUIRE_EQ(uplink.size(), 1u);
    CHECK(dynamic_cast<nas::IdentityResponse *>(uplink[0].get()) != nullptr);
}

TEST_CASE("ue/nas/mm/messaging: on a new connection, the UE takes the messages of the list unprotected again until "
          "the network sends a protected one")
{
    UeNasHarness ue;
    FakeAmf amf{ue};
    amf.secure(*Register(ue));

    // A REGISTRATION ACCEPT ("3GPP access") with a TAI list of TAC 1 in the home PLMN.
    amf.send(OctetString::FromHex("7e00420101"
                                  "54070082f610000001"));
    REQUIRE_EQ(ue.mmSubState(), NameOf(EMmSubState::MM_REGISTERED_NORMAL_SERVICE));
    REQUIRE(amf.takeUplinkNas().empty());
    ue.connectionRelease();

    // On a cell of TAC 2, out of that list, the UE registers for mobility over a new connection.
    ue.selectCell(ECellCategory::SUITABLE_CELL, 2);
    auto uplink = amf.takeUplinkNas();
    REQUIRE_EQ(uplink.size(), 1u);
    REQUIRE(dynamic_cast<nas::RegistrationRequest *>(uplink[0].get()) != nullptr);
    ue.connectionSetup();

    // The network has not protected anything on this connection yet, so an IDENTITY REQUEST for the SUCI is answered.
    ue.receive(IdentityRequest(nas::EIdentityType::SUCI));
    CHECK_EQ(amf.takeUplinkNas().size(), 1u);

    // Once it has, the same request unprotected is discarded.
    amf.send(IdentityRequest(nas::EIdentityType::SUCI));
    REQUIRE_EQ(amf.takeUplinkNas().size(), 1u);
    ue.receive(IdentityRequest(nas::EIdentityType::SUCI));
    CHECK(amf.takeUplinkNas().empty());
}
