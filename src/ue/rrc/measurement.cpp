#include "measurement.hpp"
#include "task.hpp"
#include <algorithm>
#include <array>
#include <lib/asn/rrc.hpp>
#include <lib/rrc/encode.hpp>
#include <lib/rrc/measurement.hpp>
#include <map>
#include <utils/common.hpp>

#include <asn/rrc/ASN_RRC_CGI-InfoNR.h>
#include <asn/rrc/ASN_RRC_MeasQuantityResults.h>
#include <asn/rrc/ASN_RRC_MeasResultListNR.h>
#include <asn/rrc/ASN_RRC_MeasResultServMO.h>
#include <asn/rrc/ASN_RRC_MeasurementReport-IEs.h>
#include <asn/rrc/ASN_RRC_MeasurementReport.h>
#include <asn/rrc/ASN_RRC_PLMN-IdentityInfo.h>
#include <asn/rrc/ASN_RRC_PLMN-IdentityInfoList.h>
#include <asn/rrc/ASN_RRC_RRCReconfiguration.h>
#include <asn/rrc/ASN_RRC_RRCReconfigurationComplete-IEs.h>
#include <asn/rrc/ASN_RRC_RRCReconfigurationComplete.h>

namespace nr::ue
{
namespace meas = rrc::measurement;

void UeRrcTask::clearMeasurements()
{
    m_measurements = {};
    m_a4PduIds = {};
    for (auto &entry : m_cellDesc)
        entry.second.a4 = {};
}

void UeRrcTask::receiveMeasConfig(const ASN_RRC_RRCReconfiguration &msg)
{
    meas::Target request;
    if (m_state != ERrcState::RRC_CONNECTED || !meas::ReadConfig(msg, m_measurements, request))
        return;
    if (!request.isCgi())
    {
        m_a4PduIds = {};
        for (auto &entry : m_cellDesc)
            entry.second.a4 = {};
    }

    auto *pdu = asn::New<ASN_RRC_UL_DCCH_Message>();
    pdu->message.present = ASN_RRC_UL_DCCH_MessageType_PR_c1;
    asn::MakeNew(pdu->message.choice.c1);
    auto &c1 = *pdu->message.choice.c1;
    c1.present = ASN_RRC_UL_DCCH_MessageType__c1_PR_rrcReconfigurationComplete;
    asn::MakeNew(c1.choice.rrcReconfigurationComplete);
    auto &response = *c1.choice.rrcReconfigurationComplete;
    response.rrc_TransactionIdentifier = msg.rrc_TransactionIdentifier;
    response.criticalExtensions.present =
        ASN_RRC_RRCReconfigurationComplete__criticalExtensions_PR_rrcReconfigurationComplete;
    asn::MakeNew(response.criticalExtensions.choice.rrcReconfigurationComplete);
    sendRrcMessage(pdu);
    asn::Free(asn_DEF_ASN_RRC_UL_DCCH_Message, pdu);
    evaluateMeasurements(request);
}

static void SetPower(ASN_RRC_MeasResultNR &cell, int dbm)
{
    // RLS distance-based power is the simulated SS-RSRP proxy. TS 38.133
    // reporting bins: 1 = [-156,-155), 126 = [-31,-30), 127 = >= -30 dBm.
    auto &ssb = cell.measResult.cellResults.resultsSSB_Cell;
    asn::MakeNew(ssb);
    asn::MakeNew(ssb->rsrp);
    *ssb->rsrp = std::clamp(dbm + 157, 0, 127);
}

static void SetCgi(ASN_RRC_MeasResultNR &cell, const UeCellDesc &observed)
{
    // UERANSIM broadcasts one PLMN per cell. Reuse only fields decoded from this cell's SIB1.
    const auto &sib = observed.sib1;
    asn::MakeNew(cell.ext1);
    asn::MakeNew(cell.ext1->cgi_Info);
    auto &list = cell.ext1->cgi_Info->plmn_IdentityInfoList;
    asn::MakeNew(list);
    auto *info = asn::New<ASN_RRC_PLMN_IdentityInfo>();
    asn::SequenceAdd(*list, info);
    asn::SequenceAdd(info->plmn_IdentityList, asn::rrc::NewPlmnId(sib.plmn));
    asn::SetBitStringLong<36>(sib.nci, info->cellIdentity);
    asn::MakeNew(info->trackingAreaCode);
    asn::SetBitStringInt<24>(sib.tac, *info->trackingAreaCode);
    info->cellReservedForOperatorUse = sib.operatorReserved
                                           ? ASN_RRC_PLMN_IdentityInfo__cellReservedForOperatorUse_reserved
                                           : ASN_RRC_PLMN_IdentityInfo__cellReservedForOperatorUse_notReserved;
}

void UeRrcTask::evaluateMeasurements(meas::Target request, uint32_t failedPdu)
{
    if (m_measurements.frequencies.empty() || m_state != ERrcState::RRC_CONNECTED)
        return;
    int active = m_base->shCtx.currentCell.get<int>([](auto &v) { return v.cellId; });
    auto now = utils::CurrentTimeMillis();
    auto fresh = [now](const UeCellDesc &cell) {
        return cell.ssb.pci >= 0 && cell.dbm >= -120 && cell.dbm < 0 && now - cell.ssb.received <= 2000;
    };
    auto identified = [now](const UeCellDesc &cell) {
        return cell.mib.hasMib && cell.sib1.hasSib1 && cell.sib1Received > 0 && now - cell.sib1Received <= 5000;
    };
    if (!active || !hasSignalToCell(active))
        return;
    const auto &serving = m_cellDesc.at(active);
    if (!fresh(serving) || !identified(serving))
        return;

    // Count even same-frequency signals without SIB1. A PCI collision makes a
    // later targeted CGI request ambiguous, including a collision with our PCell.
    std::map<std::pair<int, int>, int> counts;
    for (const auto &entry : m_cellDesc)
    {
        const auto &cell = entry.second;
        if (fresh(cell))
            ++counts[{cell.ssb.arfcn, cell.ssb.pci}];
    }

    std::array<bool, meas::MAX_OBJECTS> entered{};
    std::array<std::vector<const UeCellDesc *>, meas::MAX_OBJECTS> results;
    for (auto &[id, cell] : m_cellDesc)
    {
        int object = m_measurements.objectId(cell.ssb.arfcn);
        if (!object || id == active || !fresh(cell) || !identified(cell) ||
            counts[{cell.ssb.arfcn, cell.ssb.pci}] != 1 ||
            (cell.sib1.plmn == serving.sib1.plmn && cell.sib1.nci == serving.sib1.nci))
        {
            cell.a4 = {};
            continue;
        }
        if (request.isCgi())
        {
            if (object == request.objectId && cell.ssb.pci == request.pci && cell.a4.inside)
                sendMeasurementReport(request, serving, {&cell});
            continue;
        }
        auto deadline = cell.a4.deadline;
        entered[object - 1] |= cell.a4.update(m_measurements, cell.dbm, now);
        if (cell.a4.deadline && !deadline)
            setTimerAbsolute(TIMER_ID_A4, cell.a4.deadline);
        if (cell.a4.inside)
            results[object - 1].push_back(&cell);
    }
    for (int i = 0; i < meas::MAX_OBJECTS; ++i)
    {
        // r1: one event report. If RLS did not acknowledge its delivery, allow
        // one retry with fresh observations, unless a newer report superseded it.
        bool retry = failedPdu && m_a4PduIds[i] == failedPdu;
        if (!entered[i] && !retry)
            continue;
        m_a4PduIds[i] = 0;
        auto &cells = results[i];
        if (cells.empty())
            continue;
        std::sort(cells.begin(), cells.end(),
                  [](auto *a, auto *b) { return a->dbm != b->dbm ? a->dbm > b->dbm : a->ssb.pci < b->ssb.pci; });
        if (cells.size() > meas::MAX_CELLS)
            cells.resize(meas::MAX_CELLS);
        if (entered[i])
            m_a4PduIds[i] = NmUeRrcToRls::A4_PDU | ++m_nextA4PduId;
        sendMeasurementReport(meas::Target{i + 1}, serving, cells, m_a4PduIds[i]);
    }
}

void UeRrcTask::sendMeasurementReport(meas::Target target, const UeCellDesc &serving,
                                      const std::vector<const UeCellDesc *> &cells, uint32_t pduId)
{
    auto *pdu = NewMeasurementReport(target, serving, cells);
    m_logger->debug("Sending simulated RLS MeasurementReport measId=%d cells=%zu", target.measId(), cells.size());
    sendRrcMessage(pdu, pduId);
    asn::Free(asn_DEF_ASN_RRC_UL_DCCH_Message, pdu);
}

ASN_RRC_UL_DCCH_Message *NewMeasurementReport(meas::Target target, const UeCellDesc &serving,
                                              const std::vector<const UeCellDesc *> &cells)
{
    auto *pdu = asn::New<ASN_RRC_UL_DCCH_Message>();
    pdu->message.present = ASN_RRC_UL_DCCH_MessageType_PR_c1;
    asn::MakeNew(pdu->message.choice.c1);
    auto &c1 = *pdu->message.choice.c1;
    c1.present = ASN_RRC_UL_DCCH_MessageType__c1_PR_measurementReport;
    asn::MakeNew(c1.choice.measurementReport);
    auto &ext = c1.choice.measurementReport->criticalExtensions;
    ext.present = ASN_RRC_MeasurementReport__criticalExtensions_PR_measurementReport;
    asn::MakeNew(ext.choice.measurementReport);
    auto &out = ext.choice.measurementReport->measResults;
    out.measId = target.measId();
    auto *pcell = asn::New<ASN_RRC_MeasResultServMO>();
    pcell->servCellId = 0;
    SetPower(pcell->measResultServingCell, serving.dbm);
    asn::SequenceAdd(out.measResultServingMOList, pcell);
    asn::MakeNew(out.measResultNeighCells);
    out.measResultNeighCells->present = ASN_RRC_MeasResults__measResultNeighCells_PR_measResultListNR;
    auto &list = out.measResultNeighCells->choice.measResultListNR;
    asn::MakeNew(list);
    for (auto *cell : cells)
    {
        auto *nr = asn::New<ASN_RRC_MeasResultNR>();
        asn::SequenceAdd(*list, nr);
        asn::MakeNew(nr->physCellId);
        *nr->physCellId = cell->ssb.pci;
        if (!target.isCgi())
            SetPower(*nr, cell->dbm);
        else
            SetCgi(*nr, *cell);
    }
    return pdu;
}
} // namespace nr::ue
