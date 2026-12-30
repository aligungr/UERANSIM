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
#include <lib/nas/utils.hpp>
#include <test/support/fake_amf.hpp>
#include <test/support/ue_nas_harness.hpp>
#include <ue/types.hpp>
#include <utils/octet_string.hpp>
#include <utils/octet_view.hpp>

using namespace nr::ue;

static std::string NameOf(EMmSubState state)
{
    return ToJson(state).str();
}

// A UE with one IPv4 PDU session on DNN "internet" in its config.
static UeConfig ConfigWithSession()
{
    auto config = UeNasHarness::DefaultConfig();
    SessionConfig session{};
    session.type = nas::EPduSessionType::IPV4;
    session.apn = "internet";
    config.defaultSessions.push_back(session);
    return config;
}

template <typename T>
static std::unique_ptr<T> TakeOnly(std::vector<std::unique_ptr<nas::NasMessage>> uplink)
{
    REQUIRE_EQ(uplink.size(), 1u);
    auto *msg = dynamic_cast<T *>(uplink[0].get());
    REQUIRE(msg != nullptr);
    uplink[0].release();
    return std::unique_ptr<T>{msg};
}

static nas::RegistrationAccept RegistrationAcceptWithGuti()
{
    nas::RegistrationAccept accept;
    accept.registrationResult.registrationResult = nas::E5gsRegistrationResult::THREEGPP_ACCESS;
    nas::IE5gsMobileIdentity guti{};
    guti.type = nas::EIdentityType::GUTI;
    guti.gutiOrTmsi.plmn.mcc = 286;
    guti.gutiOrTmsi.plmn.mnc = 1;
    guti.gutiOrTmsi.amfRegionId = 2;
    guti.gutiOrTmsi.amfSetId = 1;
    guti.gutiOrTmsi.amfPointer = 0;
    guti.gutiOrTmsi.tmsi = octet4{0x12345678};
    accept.mobileIdentity = std::move(guti);
    // The TAI of the harness cell (TAC 1).
    accept.taiList = nas::IE5gsTrackingAreaIdentityList{};
    nas::utils::AddToTaiList(*accept.taiList, nas::VTrackingAreaIdentity{nas::VPlmn{286, 1, false}, octet3{1}});
    return accept;
}

static OctetString DlNasTransport(const std::string &smMessage)
{
    nas::DlNasTransport transport;
    transport.payloadContainerType.payloadContainerType = nas::EPayloadContainerType::N1_SM_INFORMATION;
    transport.payloadContainer.data = OctetString::FromHex(smMessage);

    OctetString pdu;
    nas::EncodeNasMessage(transport, pdu);
    return pdu;
}

// The PDU SESSION ESTABLISHMENT REQUESTs among the uplink NAS messages.
static std::vector<int> EstablishmentRequests(const std::vector<std::unique_ptr<nas::NasMessage>> &uplink)
{
    std::vector<int> psis;
    for (auto &msg : uplink)
    {
        auto *transport = dynamic_cast<nas::UlNasTransport *>(msg.get());
        if (transport == nullptr)
            continue;
        auto decoded = nas::DecodeNasMessage(OctetView{transport->payloadContainer.data});
        auto *sm = dynamic_cast<nas::SmMessage *>(decoded.get());
        if (sm != nullptr && sm->messageType == nas::EMessageType::PDU_SESSION_ESTABLISHMENT_REQUEST)
            psis.push_back(sm->pduSessionId);
    }
    return psis;
}

// The UE registers and sets up the PDU session of its config, which gets PSI 1.
static void RegisterWithSession(UeNasHarness &ue, FakeAmf &amf)
{
    ue.selectCell();
    ue.connectionSetup();
    amf.secure(*TakeOnly<nas::RegistrationRequest>(ue.takeUplinkNas()));

    amf.send(RegistrationAcceptWithGuti());
    REQUIRE_EQ(EstablishmentRequests(amf.takeUplinkNas()), std::vector<int>{1});

    // PDU SESSION ESTABLISHMENT ACCEPT for PSI 1, PTI 1: IPv4 and SSC mode 1; one QoS rule (QRI 1, create, default,
    // a match-all packet filter, precedence 255, QFI 1); session AMBR 1 Mbps both ways; PDU address 10.45.0.2.
    amf.send(DlNasTransport("2e0101c211"
                            "000901000631310101ff01"
                            "06060001060001"
                            "2905010a2d0002"));
    REQUIRE(amf.takeUplinkNas().empty());
}

TEST_CASE("ue/nas/mm/service: after a SERVICE REJECT with cause #9, the PDU sessions are established again once the "
          "UE has registered again")
{
    UeNasHarness ue{ConfigWithSession()};
    FakeAmf amf{ue};
    RegisterWithSession(ue, amf);

    ue.connectionRelease();
    ue.takeToRrc();

    // Uplink data in 5GMM-IDLE: the UE asks for service.
    ue.sendUplinkData(1);
    ue.connectionSetup();
    TakeOnly<nas::ServiceRequest>(amf.takeUplinkNas());
    CHECK_EQ(ue.mmSubState(), NameOf(EMmSubState::MM_SERVICE_REQUEST_INITIATED_PS));

    // The network no longer knows the UE (e.g. a restarted AMF), TS 24.501 5.6.1.5: the UE enters
    // 5GMM-DEREGISTERED and registers again.
    nas::ServiceReject reject;
    reject.mmCause.value = nas::EMmCause::UE_IDENTITY_CANNOT_BE_DERIVED_FROM_NETWORK;
    amf.send(reject);

    auto request = TakeOnly<nas::RegistrationRequest>(ue.takeUplinkNas());
    CHECK_EQ(request->registrationType.registrationType, nas::ERegistrationType::INITIAL_REGISTRATION);
    amf.secure(*request);

    // Registered again, the UE sets up the session of its config again.
    amf.send(RegistrationAcceptWithGuti());
    CHECK_EQ(EstablishmentRequests(amf.takeUplinkNas()), std::vector<int>{1});
}
