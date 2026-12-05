//
// This file is a part of UERANSIM project.
// Copyright (c) 2027 ALİ GÜNGÖR.
//
// https://github.com/aligungr/UERANSIM/
// See README, LICENSE, and CONTRIBUTING files for licensing details.
//

#include "mm.hpp"

#include <lib/nas/utils.hpp>
#include <ue/nas/enc.hpp>
#include <ue/nas/sm/sm.hpp>
#include <ue/rrc/task.hpp>

namespace nr::ue
{

static bool IsInitialNasMessage(const nas::PlainMmMessage &msg)
{
    auto msgType = msg.messageType;
    return msgType == nas::EMessageType::REGISTRATION_REQUEST ||
           msgType == nas::EMessageType::DEREGISTRATION_REQUEST_UE_ORIGINATING ||
           msgType == nas::EMessageType::SERVICE_REQUEST;
}

// TS 24.501 §4.4.4.2: the messages the UE takes without integrity protection until the network has established secure
// exchange of NAS messages, as in certain situations the network sends them before security can be activated.
static bool IsAcceptedWithoutIntegrity(const nas::PlainMmMessage &msg,
                                       const nas::DeRegistrationRequestUeOriginating *lastDeregistrationRequest)
{
    switch (msg.messageType)
    {
    case nas::EMessageType::IDENTITY_REQUEST:
        return ((const nas::IdentityRequest &)msg).identityType.value == nas::EIdentityType::SUCI;
    case nas::EMessageType::AUTHENTICATION_REQUEST:
    case nas::EMessageType::AUTHENTICATION_RESULT:
    case nas::EMessageType::AUTHENTICATION_REJECT:
        return true;
    case nas::EMessageType::REGISTRATION_REJECT: {
        // Not with cause #76, #78, #81 or #82.
        int cause = static_cast<int>(((const nas::RegistrationReject &)msg).mmCause.value);
        return cause != 76 && cause != 78 && cause != 81 && cause != 82;
    }
    case nas::EMessageType::SERVICE_REJECT: {
        // Not with cause #76 or #78.
        int cause = static_cast<int>(((const nas::ServiceReject &)msg).mmCause.value);
        return cause != 76 && cause != 78;
    }
    case nas::EMessageType::DEREGISTRATION_ACCEPT_UE_ORIGINATING:
        // Only for a de-registration that is not for switch off.
        return lastDeregistrationRequest &&
               lastDeregistrationRequest->deRegistrationType.switchOff == nas::ESwitchOff::NORMAL_DE_REGISTRATION;
    default:
        return false;
    }
}

static bool HasNonCleartext(const nas::PlainMmMessage &msg)
{
    if (msg.messageType == nas::EMessageType::REGISTRATION_REQUEST)
    {
        auto &regReq = (nas::RegistrationRequest &)(msg);
        return regReq.nasMessageContainer || regReq.nonCurrentNgKsi || regReq.micoIndication ||
               regReq.networkSlicingIndication || regReq.mmCapability || regReq.requestedNSSAI ||
               regReq.requestedDrxParameters || regReq.uesUsageSetting || regReq.updateType ||
               regReq.uplinkDataStatus || regReq.allowedPduSessionStatus || regReq.lastVisitedRegisteredTai ||
               regReq.s1UeNetworkCapability || regReq.pduSessionStatus || regReq.payloadContainer ||
               regReq.ladnIndication;
    }
    else if (msg.messageType == nas::EMessageType::SERVICE_REQUEST)
    {
        auto &servReq = (nas::ServiceRequest &)(msg);
        return servReq.nasMessageContainer || servReq.uplinkDataStatus || servReq.pduSessionStatus ||
               servReq.allowedPduSessionStatus;
    }
    return false;
}

static void RemoveCleartextIEs(nas::PlainMmMessage &msg, OctetString &&nasMsgContainer)
{
    if (msg.messageType == nas::EMessageType::REGISTRATION_REQUEST)
    {
        auto &regReq = (nas::RegistrationRequest &)(msg);

        if (nasMsgContainer.length() == 0)
            regReq.nasMessageContainer = std::nullopt;
        else
        {
            regReq.nasMessageContainer = nas::IENasMessageContainer{};
            regReq.nasMessageContainer->data = std::move(nasMsgContainer);
            // Requested NSSAI belongs in the ciphered NAS container, not the outer request.
            regReq.requestedNSSAI = std::nullopt;
        }

        regReq.nonCurrentNgKsi = std::nullopt;
        regReq.micoIndication = std::nullopt;
        regReq.networkSlicingIndication = std::nullopt;
        regReq.mmCapability = std::nullopt;
        regReq.requestedDrxParameters = std::nullopt;
        regReq.uesUsageSetting = std::nullopt;
        regReq.updateType = std::nullopt;
        regReq.uplinkDataStatus = std::nullopt;
        regReq.allowedPduSessionStatus = std::nullopt;
        regReq.lastVisitedRegisteredTai = std::nullopt;
        regReq.s1UeNetworkCapability = std::nullopt;
        regReq.pduSessionStatus = std::nullopt;
        regReq.payloadContainer = std::nullopt;
        regReq.ladnIndication = std::nullopt;
    }
    else if (msg.messageType == nas::EMessageType::SERVICE_REQUEST)
    {
        auto &servReq = (nas::ServiceRequest &)(msg);

        if (nasMsgContainer.length() == 0)
            servReq.nasMessageContainer = std::nullopt;
        else
        {
            servReq.nasMessageContainer = nas::IENasMessageContainer{};
            servReq.nasMessageContainer->data = std::move(nasMsgContainer);
        }

        servReq.uplinkDataStatus = std::nullopt;
        servReq.pduSessionStatus = std::nullopt;
        servReq.allowedPduSessionStatus = std::nullopt;
    }
}

EProcRc NasMm::sendNasMessage(const nas::PlainMmMessage &msg)
{
    if (!m_base->shCtx.hasActiveCell())
    {
        m_logger->debug("NAS Transport aborted, no active cell");
        return EProcRc::STAY;
    }

    if (m_cmState == ECmState::CM_IDLE && !IsInitialNasMessage(msg))
    {
        m_logger->warn("NAS Transport aborted, Service Request is needed for uplink signalling");
        if (m_mmState != EMmState::MM_SERVICE_REQUEST_INITIATED)
            serviceRequestRequiredForSignalling();
        return EProcRc::STAY;
    }

    bool hasNsCtx =
        m_usim->m_currentNsCtx && (m_usim->m_currentNsCtx->integrity != nas::ETypeOfIntegrityProtectionAlgorithm::IA0 ||
                                   m_usim->m_currentNsCtx->ciphering != nas::ETypeOfCipheringAlgorithm::EA0);

    OctetString pdu;
    if (hasNsCtx)
    {
        if (m_usim->m_currentNsCtx->uplinkCount.sqn == 0xFF &&
            static_cast<int>(m_usim->m_currentNsCtx->uplinkCount.overflow) == 0xFFFF)
        {
            m_logger->warn("Uplink NAS Count about to wrap around, performing local release of NAS connection and "
                           "deleting current NSC");
            m_usim->m_currentNsCtx = nullptr;
            localReleaseConnection(false);
            return EProcRc::STAY;
        }

        if (msg.messageType == nas::EMessageType::REGISTRATION_REQUEST ||
            msg.messageType == nas::EMessageType::SERVICE_REQUEST)
        {
            if (m_cmState == ECmState::CM_IDLE)
            {
                auto copy = nas::utils::DeepCopyMsg(msg);
                if (HasNonCleartext(msg))
                {
                    auto temporary =
                        nas_enc::Encrypt(*m_usim->m_currentNsCtx, (nas::PlainMmMessage &)*copy, false, false);
                    m_usim->m_currentNsCtx->rollbackCountOnEncrypt();
                    auto content = temporary->plainNasMessage.copy();
                    RemoveCleartextIEs((nas::PlainMmMessage &)*copy, std::move(content));
                }
                auto copySecured = nas_enc::Encrypt(*m_usim->m_currentNsCtx, (nas::PlainMmMessage &)*copy, true, true);
                nas::EncodeNasMessage(*copySecured, pdu);
            }
            else
            {
                auto encrypted = nas_enc::Encrypt(*m_usim->m_currentNsCtx, msg, false, false);
                nas::EncodeNasMessage(*encrypted, pdu);
            }
        }
        else if (msg.messageType == nas::EMessageType::DEREGISTRATION_REQUEST_UE_ORIGINATING)
        {
            if (m_cmState == ECmState::CM_IDLE)
            {
                auto encrypted = nas_enc::Encrypt(*m_usim->m_currentNsCtx, msg, true, true);
                nas::EncodeNasMessage(*encrypted, pdu);
            }
            else
            {
                auto encrypted = nas_enc::Encrypt(*m_usim->m_currentNsCtx, msg, false, false);
                nas::EncodeNasMessage(*encrypted, pdu);
            }
        }
        else
        {
            auto encrypted = nas_enc::Encrypt(*m_usim->m_currentNsCtx, msg, false, false);
            nas::EncodeNasMessage(*encrypted, pdu);
        }
    }
    else
    {
        if (IsInitialNasMessage(msg))
        {
            auto copy = nas::utils::DeepCopyMsg(msg);
            RemoveCleartextIEs((nas::PlainMmMessage &)*copy, {});

            nas::EncodeNasMessage(*copy, pdu);
        }
        else
        {
            nas::EncodeNasMessage(msg, pdu);
        }
    }

    auto m = std::make_unique<NmUeNasToRrc>(NmUeNasToRrc::UPLINK_NAS_DELIVERY);
    m->pduId = 0;
    m->nasPdu = std::move(pdu);
    m_base->rrcTask->push(std::move(m));

    return EProcRc::OK;
}

void NasMm::receiveNasMessage(const nas::NasMessage &msg)
{
    if (msg.epd == nas::EExtendedProtocolDiscriminator::SESSION_MANAGEMENT_MESSAGES)
    {
        m_logger->warn("Bad constructed message received (SM)");
        sendMmStatus(nas::EMmCause::MESSAGE_TYPE_NOT_COMPATIBLE_WITH_PROTOCOL_STATE);
        return;
    }

    auto &mmMsg = (const nas::MmMessage &)msg;

    if (mmMsg.sht == nas::ESecurityHeaderType::NOT_PROTECTED)
    {
        auto &plainMsg = (const nas::PlainMmMessage &)mmMsg;

        // TS 24.501 §4.4.4.2: once the network has established secure exchange of NAS messages on the connection, the
        // UE discards every message that is not integrity protected; until then, all but a few. Without a current
        // context there is nothing to check a protected message with, so the exchange is not established then,
        // whatever happened earlier on the connection.
        if (m_secureExchange && m_usim->m_currentNsCtx)
        {
            m_logger->err(
                "Not integrity protected NAS message received after security establishment. Ignoring received "
                "NAS message");
            return;
        }
        if (!IsAcceptedWithoutIntegrity(plainMsg, m_lastDeregistrationRequest.get()))
        {
            m_logger->err(
                "Not integrity protected NAS message received before security establishment. Ignoring received "
                "NAS message");
            return;
        }

        receiveMmMessage(plainMsg);
        return;
    }

    auto &securedMm = (const nas::SecuredMmMessage &)mmMsg;

    if (mmMsg.sht == nas::ESecurityHeaderType::INTEGRITY_PROTECTED_WITH_NEW_SECURITY_CONTEXT)
    {
        std::unique_ptr<nas::NasMessage> smcMsg;
        try
        {
            smcMsg = nas::DecodeNasMessage(OctetView{securedMm.plainNasMessage});
        }
        catch (const nas::NasDecodeError &e)
        {
            receiveUndecodableMessage(e);
            return;
        }

        if (smcMsg->epd != nas::EExtendedProtocolDiscriminator::MOBILITY_MANAGEMENT_MESSAGES ||
            (((const nas::MmMessage &)(*smcMsg)).sht != nas::ESecurityHeaderType::NOT_PROTECTED) ||
            (((const nas::PlainMmMessage &)(*smcMsg)).messageType != nas::EMessageType::SECURITY_MODE_COMMAND))
        {
            m_logger->warn("A valid Security Mode Command expected for given SHT. Ignoring received NAS message");
            sendMmStatus(nas::EMmCause::UNSPECIFIED_PROTOCOL_ERROR);
            return;
        }

        ((nas::SecurityModeCommand &)(*smcMsg))._macForNewSC = securedMm.messageAuthenticationCode;
        ((nas::SecurityModeCommand &)(*smcMsg))._originalPlainNasPdu = securedMm.plainNasMessage.copy();

        receiveMmMessage((const nas::PlainMmMessage &)(*smcMsg));
        return;
    }

    if (mmMsg.sht == nas::ESecurityHeaderType::INTEGRITY_PROTECTED_AND_CIPHERED_WITH_NEW_SECURITY_CONTEXT)
    {
        m_logger->warn("Bad constructed message received (SHT)");
        sendMmStatus(nas::EMmCause::UNSPECIFIED_PROTOCOL_ERROR);
        return;
    }

    if (!m_usim->m_currentNsCtx)
    {
        m_logger->err("Secured NAS message received while no security context");
        sendMmStatus(nas::EMmCause::MESSAGE_NOT_COMPATIBLE_WITH_PROTOCOL_STATE);
        return;
    }

    if (m_usim->m_currentNsCtx->integrity != nas::ETypeOfIntegrityProtectionAlgorithm::IA0)
    {
        if (!checkForReplay(securedMm))
        {
            m_logger->warn("Replayed NAS message detected, discarding the message");
            return;
        }
    }

    std::unique_ptr<nas::NasMessage> decrypted;
    try
    {
        decrypted = nas_enc::Decrypt(*m_usim->m_currentNsCtx, securedMm);
    }
    catch (const nas::NasDecodeError &e)
    {
        // The message passed the integrity check, but what it protects does not decode.
        m_secureExchange = true;
        receiveUndecodableMessage(e);
        return;
    }
    if (decrypted == nullptr)
    {
        m_logger->err("MAC mismatch in NAS encryption. Ignoring received NAS Message.");
        sendMmStatus(nas::EMmCause::MAC_FAILURE);
        return;
    }

    // Integrity protected with the current context: the network has established secure exchange on the connection.
    m_secureExchange = true;

    auto &innerMsg = *decrypted;
    if (innerMsg.epd == nas::EExtendedProtocolDiscriminator::MOBILITY_MANAGEMENT_MESSAGES)
    {
        auto &innerMm = (const nas::MmMessage &)innerMsg;
        if (innerMm.sht == nas::ESecurityHeaderType::NOT_PROTECTED)
            receiveMmMessage((const nas::PlainMmMessage &)innerMm);
        else
        {
            m_logger->warn("Nested protected NAS messages detected");
            receiveNasMessage(innerMsg);
        }
    }
    else if (innerMsg.epd == nas::EExtendedProtocolDiscriminator::SESSION_MANAGEMENT_MESSAGES)
    {
        m_sm->receiveSmMessage((const nas::SmMessage &)(innerMsg));
    }
    else
    {
        m_logger->warn("Bad constructed message received (EPD)");
        sendMmStatus(nas::EMmCause::MESSAGE_TYPE_NON_EXISTENT_OR_NOT_IMPLEMENTED);
    }
}

// TS 24.501 §7: a message that does not decode is ignored, or answered with a status message that says why.
void NasMm::receiveUndecodableMessage(const nas::NasDecodeError &error)
{
    m_logger->err("NAS message could not be decoded: %s", error.what());

    if (error.failure == nas::EDecodeFailure::TOO_SHORT || error.failure == nas::EDecodeFailure::UNKNOWN_PROTOCOL)
        return;

    if (error.epd == nas::EExtendedProtocolDiscriminator::SESSION_MANAGEMENT_MESSAGES)
        m_sm->receiveUndecodableMessage(error);
    else if (error.failure == nas::EDecodeFailure::UNKNOWN_MESSAGE_TYPE)
        sendMmStatus(nas::EMmCause::MESSAGE_TYPE_NON_EXISTENT_OR_NOT_IMPLEMENTED);
    else
        sendMmStatus(nas::EMmCause::INVALID_MANDATORY_INFORMATION);
}

void NasMm::receiveMmMessage(const nas::PlainMmMessage &msg)
{
    switch (msg.messageType)
    {
    case nas::EMessageType::REGISTRATION_ACCEPT:
        receiveRegistrationAccept((const nas::RegistrationAccept &)msg);
        break;
    case nas::EMessageType::REGISTRATION_REJECT:
        receiveRegistrationReject((const nas::RegistrationReject &)msg);
        break;
    case nas::EMessageType::DEREGISTRATION_ACCEPT_UE_ORIGINATING:
        receiveDeregistrationAccept((const nas::DeRegistrationAcceptUeOriginating &)msg);
        break;
    case nas::EMessageType::DEREGISTRATION_REQUEST_UE_TERMINATED:
        receiveDeregistrationRequest((const nas::DeRegistrationRequestUeTerminated &)msg);
        break;
    case nas::EMessageType::SERVICE_REJECT:
        receiveServiceReject((const nas::ServiceReject &)msg);
        break;
    case nas::EMessageType::SERVICE_ACCEPT:
        receiveServiceAccept((const nas::ServiceAccept &)msg);
        break;
    case nas::EMessageType::CONFIGURATION_UPDATE_COMMAND:
        receiveConfigurationUpdate((const nas::ConfigurationUpdateCommand &)msg);
        break;
    case nas::EMessageType::AUTHENTICATION_REQUEST:
        receiveAuthenticationRequest((const nas::AuthenticationRequest &)msg);
        break;
    case nas::EMessageType::AUTHENTICATION_REJECT:
        receiveAuthenticationReject((const nas::AuthenticationReject &)msg);
        break;
    case nas::EMessageType::AUTHENTICATION_RESULT:
        receiveAuthenticationResult((const nas::AuthenticationResult &)msg);
        break;
    case nas::EMessageType::IDENTITY_REQUEST:
        receiveIdentityRequest((const nas::IdentityRequest &)msg);
        break;
    case nas::EMessageType::SECURITY_MODE_COMMAND:
        receiveSecurityModeCommand((const nas::SecurityModeCommand &)msg);
        break;
    case nas::EMessageType::FIVEG_MM_STATUS:
        receiveMmStatus((const nas::FiveGMmStatus &)msg);
        break;
    case nas::EMessageType::DL_NAS_TRANSPORT:
        receiveDlNasTransport((const nas::DlNasTransport &)msg);
        break;
    default:
        // TS 24.501 §7.4: a message type the UE does not implement, such as one only the UE sends.
        m_logger->err("Unhandled NAS MM message received [%d]", (int)msg.messageType);
        sendMmStatus(nas::EMmCause::MESSAGE_TYPE_NON_EXISTENT_OR_NOT_IMPLEMENTED);
        break;
    }
}

void NasMm::sendMmStatus(nas::EMmCause cause)
{
    m_logger->warn("Sending MM Status with cause [%s]", nas::utils::EnumToString(cause));

    nas::FiveGMmStatus m;
    m.mmCause.value = cause;
    sendNasMessage(m);
}

void NasMm::receiveMmStatus(const nas::FiveGMmStatus &msg)
{
    m_logger->err("MM status received with cause [%s]", nas::utils::EnumToString(msg.mmCause.value));
}

bool NasMm::checkForReplay(const nas::SecuredMmMessage &msg)
{
    int n = static_cast<int>(msg.sequenceNumber);

    if (m_usim->m_currentNsCtx)
    {
        auto &lastNasSequenceNums = m_usim->m_currentNsCtx->lastNasSequenceNums;

        for (int seq : lastNasSequenceNums)
            if (seq == n)
                return false;

        lastNasSequenceNums.push_back(n);
        while (lastNasSequenceNums.size() > 16)
            lastNasSequenceNums.pop_front();
    }

    return true;
}

} // namespace nr::ue
