//
// This file is a part of UERANSIM project.
// Copyright (c) 2027 ALİ GÜNGÖR.
//
// https://github.com/aligungr/UERANSIM/
// See README, LICENSE, and CONTRIBUTING files for licensing details.
//

#include "fake_amf.hpp"

#include <stdexcept>
#include <utility>

#include <lib/crypt/crypt.hpp>
#include <lib/crypt/milenage.hpp>
#include <lib/nas/encode.hpp>
#include <ue/nas/enc.hpp>
#include <ue/nas/keys.hpp>
#include <utils/octet_view.hpp>

using namespace nr::ue;

static constexpr int NG_KSI = 1;
static constexpr auto INTEGRITY = nas::ETypeOfIntegrityProtectionAlgorithm::IA2_128;
static constexpr auto CIPHERING = nas::ETypeOfCipheringAlgorithm::EA2_128;

static bool IsCiphered(nas::ESecurityHeaderType sht)
{
    return sht == nas::ESecurityHeaderType::INTEGRITY_PROTECTED_AND_CIPHERED ||
           sht == nas::ESecurityHeaderType::INTEGRITY_PROTECTED_AND_CIPHERED_WITH_NEW_SECURITY_CONTEXT;
}

static NasCount Next(NasCount count)
{
    count.sqn = static_cast<uint8_t>(((int)count.sqn + 1) & 0xFF);
    if (count.sqn == 0)
        count.overflow = octet2(((int)count.overflow + 1) & 0xFFFF);
    return count;
}

FakeAmf::FakeAmf(UeNasHarness &ue) : m_ue{ue}
{
}

void FakeAmf::secure(const nas::RegistrationRequest &request)
{
    if (!request.ueSecurityCapability.has_value())
        throw std::runtime_error("The registration request has no UE security capability to replay");

    authenticate();
    controlSecurityMode(*request.ueSecurityCapability);
}

void FakeAmf::send(const nas::PlainMmMessage &msg)
{
    OctetString pdu;
    nas::EncodeNasMessage(msg, pdu);
    send(pdu);
}

void FakeAmf::send(const OctetString &plainNasPdu)
{
    m_ue.receive(protect(nas::ESecurityHeaderType::INTEGRITY_PROTECTED_AND_CIPHERED, plainNasPdu));
}

std::vector<std::unique_ptr<nas::NasMessage>> FakeAmf::takeUplinkNas()
{
    std::vector<std::unique_ptr<nas::NasMessage>> uplink;
    for (auto &msg : m_ue.takeUplinkNas())
        uplink.push_back(open(std::move(msg)));
    return uplink;
}

// 5G AKA, as the AUSF and the SEAF of TS 33.501 §6.1.3.2 run it, with a fresh SQN each time (TS 33.102 Annex C).
void FakeAmf::authenticate()
{
    auto &config = m_ue.config();
    auto opc = config.opType == OpType::OPC ? config.opC.copy() : crypto::milenage::CalculateOpC(config.opC, config.key);

    m_seq++;
    auto sqn = OctetString::FromOctet8(m_seq << 5).subCopy(2);
    auto rand = OctetString::Concat(OctetString::FromHex("23553cbe9637a89d"), OctetString::FromOctet8(m_seq));

    auto milenage = crypto::milenage::Calculate(opc, config.key, rand, sqn, config.amf);
    auto sqnXorAk = OctetString::Xor(sqn, milenage.ak);

    nas::AuthenticationRequest request;
    request.ngKSI.tsc = nas::ETypeOfSecurityContext::NATIVE_SECURITY_CONTEXT;
    request.ngKSI.ksi = NG_KSI;
    request.abba.rawData = OctetString::FromHex("0000");
    request.authParamRAND = nas::IEAuthenticationParameterRand{};
    request.authParamRAND->value = rand.copy();
    request.authParamAUTN = nas::IEAuthenticationParameterAutn{};
    request.authParamAUTN->value = OctetString::Concat(OctetString::Concat(sqnXorAk, config.amf), milenage.mac_a);
    m_ue.receive(request);

    auto snn = keys::ConstructServingNetworkName(config.hplmn);
    auto resStar = keys::CalculateResStar(OctetString::Concat(milenage.ck, milenage.ik), snn, rand, milenage.res);

    auto uplink = m_ue.takeUplinkNas();
    auto *response = uplink.size() == 1 ? dynamic_cast<nas::AuthenticationResponse *>(uplink[0].get()) : nullptr;
    if (response == nullptr || !response->authenticationResponseParameter.has_value() ||
        response->authenticationResponseParameter->rawData != resStar)
        throw std::runtime_error("The UE did not answer the AUTHENTICATION REQUEST with the expected RES*");

    m_ctx = {};
    m_ctx.tsc = nas::ETypeOfSecurityContext::NATIVE_SECURITY_CONTEXT;
    m_ctx.ngKsi = NG_KSI;
    m_ctx.keys.abba = request.abba.rawData.copy();
    m_ctx.keys.kAusf = keys::CalculateKAusfFor5gAka(milenage.ck, milenage.ik, snn, sqnXorAk);
    keys::DeriveKeysSeafAmf(config, config.hplmn, m_ctx);
}

// TS 24.501 §5.4.2: the SECURITY MODE COMMAND is integrity protected with the new context, but not ciphered.
void FakeAmf::controlSecurityMode(const nas::IEUeSecurityCapability &ueSecurityCapability)
{
    m_ctx.integrity = INTEGRITY;
    m_ctx.ciphering = CIPHERING;
    keys::DeriveNasKeys(m_ctx);

    nas::SecurityModeCommand command;
    command.selectedNasSecurityAlgorithms.integrity = INTEGRITY;
    command.selectedNasSecurityAlgorithms.ciphering = CIPHERING;
    command.ngKsi.tsc = m_ctx.tsc;
    command.ngKsi.ksi = m_ctx.ngKsi;
    command.replayedUeSecurityCapabilities = ueSecurityCapability;

    OctetString pdu;
    nas::EncodeNasMessage(command, pdu);
    m_ue.receive(protect(nas::ESecurityHeaderType::INTEGRITY_PROTECTED_WITH_NEW_SECURITY_CONTEXT, pdu));

    auto uplink = takeUplinkNas();
    if (uplink.size() != 1 || dynamic_cast<nas::SecurityModeComplete *>(uplink[0].get()) == nullptr)
        throw std::runtime_error("The UE did not answer the SECURITY MODE COMMAND with a SECURITY MODE COMPLETE");
}

OctetString FakeAmf::protect(nas::ESecurityHeaderType sht, const OctetString &plainNasPdu)
{
    auto count = m_ctx.downlinkCount;
    int bearer = m_ctx.is3gppAccess ? 1 : 2;

    auto payload = plainNasPdu.copy();
    if (IsCiphered(sht))
        crypto::EncryptEea2((uint32_t)count.toOctet4(), bearer, 1, payload, m_ctx.keys.kNasEnc);

    nas::SecuredMmMessage secured;
    secured.epd = nas::EExtendedProtocolDiscriminator::MOBILITY_MANAGEMENT_MESSAGES;
    secured.sht = sht;
    secured.messageAuthenticationCode = octet4{
        nas_enc::ComputeMac(m_ctx.integrity, count, m_ctx.is3gppAccess, false, m_ctx.keys.kNasInt, payload)};
    secured.sequenceNumber = count.sqn;
    secured.plainNasMessage = std::move(payload);
    m_ctx.downlinkCount = Next(count);

    OctetString pdu;
    nas::EncodeNasMessage(secured, pdu);
    return pdu;
}

std::unique_ptr<nas::NasMessage> FakeAmf::open(std::unique_ptr<nas::NasMessage> msg)
{
    auto *secured = dynamic_cast<nas::SecuredMmMessage *>(msg.get());
    if (secured == nullptr)
        return msg;

    // The UE's count, from the sequence number it sent (TS 24.501 §4.4.3.1).
    auto count = m_ctx.uplinkCount;
    if (secured->sequenceNumber < count.sqn)
        count.overflow = octet2(((int)count.overflow + 1) & 0xFFFF);
    count.sqn = secured->sequenceNumber;
    int bearer = m_ctx.is3gppAccess ? 1 : 2;

    auto mac = nas_enc::ComputeMac(m_ctx.integrity, count, m_ctx.is3gppAccess, true, m_ctx.keys.kNasInt,
                                   secured->plainNasMessage);
    if (mac != (uint32_t)secured->messageAuthenticationCode)
        throw std::runtime_error("An uplink NAS message failed the integrity check");
    m_ctx.uplinkCount = Next(count);

    auto plain = secured->plainNasMessage.copy();
    if (IsCiphered(secured->sht))
        crypto::DecryptEea2((uint32_t)count.toOctet4(), bearer, 0, plain, m_ctx.keys.kNasEnc);
    return nas::DecodeNasMessage(OctetView{plain});
}
