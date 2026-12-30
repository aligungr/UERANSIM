//
// This file is a part of UERANSIM project.
// Copyright (c) 2027 ALİ GÜNGÖR.
//
// https://github.com/aligungr/UERANSIM/
// See README, LICENSE, and CONTRIBUTING files for licensing details.
//

#include <memory>
#include <string>
#include <vector>

#include <ext/doctest/doctest.h>
#include <lib/nas/encode.hpp>
#include <lib/nas/msg.hpp>
#include <lib/nas/proto_conf.hpp>
#include <test/support/fake_amf.hpp>
#include <test/support/ue_nas_harness.hpp>
#include <ue/nts.hpp>
#include <ue/types.hpp>
#include <utils/octet_string.hpp>
#include <utils/octet_view.hpp>

using namespace nr::ue;

// TS 24.229 U.2.2.1 (method II) and TS 24.501 6.4.1.3: the P-CSCF addresses of a PDU session for IMS, in the extended
// protocol configuration options.

static UeConfig ConfigWithSession(const std::string &dnn)
{
    auto config = UeNasHarness::DefaultConfig();
    SessionConfig session{};
    session.type = nas::EPduSessionType::IPV4;
    session.apn = dnn;
    config.defaultSessions.push_back(session);
    return config;
}

// The UE registers and asks for the PDU session of its config, which gets PSI 1 and PTI 1.
static std::unique_ptr<nas::PduSessionEstablishmentRequest> RegisterAndRequestSession(UeNasHarness &ue, FakeAmf &amf)
{
    ue.selectCell();
    ue.connectionSetup();
    auto uplink = ue.takeUplinkNas();
    REQUIRE_EQ(uplink.size(), 1u);
    auto *registration = dynamic_cast<nas::RegistrationRequest *>(uplink[0].get());
    REQUIRE(registration != nullptr);
    amf.secure(*registration);

    // A REGISTRATION ACCEPT ("3GPP access"), on which the UE asks for its PDU session.
    amf.send(OctetString::FromHex("7e00420101"));
    uplink = amf.takeUplinkNas();
    REQUIRE_EQ(uplink.size(), 1u);
    auto *transport = dynamic_cast<nas::UlNasTransport *>(uplink[0].get());
    REQUIRE(transport != nullptr);
    auto decoded = nas::DecodeNasMessage(OctetView{transport->payloadContainer.data});
    auto *request = dynamic_cast<nas::PduSessionEstablishmentRequest *>(decoded.get());
    REQUIRE(request != nullptr);
    decoded.release();
    return std::unique_ptr<nas::PduSessionEstablishmentRequest>{request};
}

// Whether the request has a P-CSCF IPv4 Address Request container, which is empty.
static bool AsksForPcscfIpv4(const nas::PduSessionEstablishmentRequest &request)
{
    REQUIRE(request.extendedProtocolConfigurationOptions.has_value());
    auto options = request.extendedProtocolConfigurationOptions->options.copy();
    auto pco = nas::ProtocolConfigurationOptions::Decode(options.data(), static_cast<size_t>(options.length()), true);
    for (auto &item : pco->additionalParams)
    {
        if (item->id == nas::EProtocolConfigId::CONT_ID_UP_P_CSCF_IPV4_ADDRESS_REQUEST)
        {
            CHECK_EQ(item->content.length(), 0);
            return true;
        }
    }
    return false;
}

// A PDU SESSION ESTABLISHMENT ACCEPT for PSI 1, PTI 1, in a DL NAS TRANSPORT: IPv4 and SSC mode 1; one QoS rule (QRI 1,
// create, default, a match-all packet filter, precedence 255, QFI 1); session AMBR 1 Mbps both ways; PDU address
// 10.45.0.3; then the given IEs.
static OctetString EstablishmentAccept(const std::string &moreIes)
{
    nas::DlNasTransport transport;
    transport.payloadContainerType.payloadContainerType = nas::EPayloadContainerType::N1_SM_INFORMATION;
    transport.payloadContainer.data = OctetString::FromHex("2e0101c211"
                                                           "000901000631310101ff01"
                                                           "06060001060001"
                                                           "2905010a2d0003" +
                                                           moreIes);
    OctetString pdu;
    nas::EncodeNasMessage(transport, pdu);
    return pdu;
}

// The PDU session the UE has told the app it set up.
static std::vector<std::string> EstablishedPcscfAddresses(UeNasHarness &ue)
{
    for (auto &update : ue.takeStatusUpdates())
        if (update->what == NmUeStatusUpdate::SESSION_ESTABLISHMENT)
            return update->pduSession->pcscfAddresses;
    FAIL("no PDU session was established");
    return {};
}

TEST_CASE("ue/nas/sm/establishment: on the IMS DNN, the UE asks for P-CSCF IPv4 addresses and takes them from the "
          "accept in their order")
{
    UeNasHarness ue{ConfigWithSession("ImS")};
    FakeAmf amf{ue};
    CHECK(AsksForPcscfIpv4(*RegisterAndRequestSession(ue, amf)));

    // Extended PCO: PPP; a DNS server IPv4 address 8.8.8.8, then P-CSCF IPv4 addresses 10.45.0.1 and 10.45.0.2.
    amf.send(EstablishmentAccept("7b0016"
                                 "80"
                                 "000d0408080808"
                                 "000c040a2d0001"
                                 "000c040a2d0002"));
    CHECK_EQ(EstablishedPcscfAddresses(ue), std::vector<std::string>{"10.45.0.1", "10.45.0.2"});
}

TEST_CASE("ue/nas/sm/establishment: P-CSCF addresses are found after a container with a two-octet length, and a "
          "P-CSCF container of another length is skipped")
{
    UeNasHarness ue{ConfigWithSession("ims")};
    FakeAmf amf{ue};
    RegisterAndRequestSession(ue, amf);

    // Extended PCO: PPP; DNS server security information (0031H, two-octet length); a P-CSCF IPv4 address container
    // of 3 octets; the P-CSCF IPv4 address 10.45.0.1.
    amf.send(EstablishmentAccept("7b0015"
                                 "80"
                                 "0031000301c000"
                                 "000c030a2d00"
                                 "000c040a2d0001"));
    CHECK_EQ(EstablishedPcscfAddresses(ue), std::vector<std::string>{"10.45.0.1"});
}

TEST_CASE("ue/nas/sm/establishment: on another DNN, the UE does not ask for P-CSCF addresses")
{
    UeNasHarness ue{ConfigWithSession("internet")};
    FakeAmf amf{ue};
    CHECK_FALSE(AsksForPcscfIpv4(*RegisterAndRequestSession(ue, amf)));
}

TEST_CASE("ue/nas/sm/establishment: with malformed extended PCO, the session is set up without P-CSCF addresses")
{
    UeNasHarness ue{ConfigWithSession("ims")};
    FakeAmf amf{ue};
    RegisterAndRequestSession(ue, amf);

    // A P-CSCF IPv4 address, then a P-CSCF IPv4 address container whose length runs past the end of the IE.
    amf.send(EstablishmentAccept("7b000b"
                                 "80"
                                 "000c040a2d0001"
                                 "000c09"));
    CHECK(EstablishedPcscfAddresses(ue).empty());
}
