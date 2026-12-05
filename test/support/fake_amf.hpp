//
// This file is a part of UERANSIM project.
// Copyright (c) 2027 ALİ GÜNGÖR.
//
// https://github.com/aligungr/UERANSIM/
// See README, LICENSE, and CONTRIBUTING files for licensing details.
//

#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include <lib/nas/msg.hpp>
#include <test/support/ue_nas_harness.hpp>
#include <ue/types.hpp>
#include <utils/octet_string.hpp>

// The AMF of the UE in a UeNasHarness, as far as NAS security goes. It authenticates the UE with 5G AKA, takes the new
// 5G NAS security context into use with a SECURITY MODE COMMAND for [128-NIA2, 128-NEA2], and from then on protects
// what it sends and checks what the UE sends with that context (TS 24.501 §4.4, §5.4.1.2 and §5.4.2).
class FakeAmf
{
  public:
    explicit FakeAmf(UeNasHarness &ue);

    // Runs 5G AKA and the security mode control procedure with a UE that has sent the given registration request over
    // an RRC connection, and takes its answers. Afterwards the UE's current 5G NAS security context is the AMF's.
    void secure(const nas::RegistrationRequest &request);

    // Sends a downlink NAS message, integrity protected and ciphered with that context.
    void send(const nas::PlainMmMessage &msg);
    void send(const OctetString &plainNasPdu);

    // The uplink NAS messages since the last call, decoded. A protected one is checked against that context and
    // replaced by the message it carries; it throws if one fails the integrity check.
    std::vector<std::unique_ptr<nas::NasMessage>> takeUplinkNas();

  private:
    void authenticate();
    void controlSecurityMode(const nas::IEUeSecurityCapability &ueSecurityCapability);
    OctetString protect(nas::ESecurityHeaderType sht, const OctetString &plainNasPdu);
    std::unique_ptr<nas::NasMessage> open(std::unique_ptr<nas::NasMessage> msg);

  private:
    UeNasHarness &m_ue;
    // SEQ of the last SQN the AMF authenticated with.
    uint64_t m_seq{};
    // The downlink count is the next one to send with, the uplink count the next one expected.
    nr::ue::NasSecurityContext m_ctx{};
};
