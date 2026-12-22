#include "task.hpp"
#include <lib/asn/rrc.hpp>
#include <lib/rrc/encode.hpp>
#include <lib/rrc/measurement.hpp>
#include <sstream>
#include <utils/common.hpp>

#include <asn/rrc/ASN_RRC_CGI-InfoNR.h>
#include <asn/rrc/ASN_RRC_MeasQuantityResults.h>
#include <asn/rrc/ASN_RRC_MeasResultListNR.h>
#include <asn/rrc/ASN_RRC_MeasResultServMO.h>
#include <asn/rrc/ASN_RRC_MeasurementReport-IEs.h>
#include <asn/rrc/ASN_RRC_MeasurementReport.h>
#include <asn/rrc/ASN_RRC_PLMN-IdentityInfo.h>
#include <asn/rrc/ASN_RRC_PLMN-IdentityInfoList.h>
#include <asn/rrc/ASN_RRC_RRCReconfigurationComplete.h>

namespace nr::gnb
{
namespace meas = rrc::measurement;

void GnbRrcTask::configureMeasurements(RrcUeContext &ue, MeasurementSession::Request request)
{
    auto &session = ue.measurements;
    auto target = request.target;
    session.begin(request, getNextTid(), utils::CurrentTimeMillis() + m_config->measTimeoutMs);
    setTimerAbsolute(TIMER_ID_MEASUREMENT, session.deadline);
    auto *pdu = asn::New<ASN_RRC_DL_DCCH_Message>();
    pdu->message.present = ASN_RRC_DL_DCCH_MessageType_PR_c1;
    asn::MakeNew(pdu->message.choice.c1);
    auto &c1 = *pdu->message.choice.c1;
    c1.present = ASN_RRC_DL_DCCH_MessageType__c1_PR_rrcReconfiguration;
    c1.choice.rrcReconfiguration =
        meas::NewConfig(session.pendingTid, m_config->measurements, target, session.previousCgiId);
    if (target.isCgi())
        session.previousCgiId = target.measId();
    sendRrcMessage(ue.ueId, pdu);
    asn::Free(asn_DEF_ASN_RRC_DL_DCCH_Message, pdu);
}

void GnbRrcTask::advanceMeasurements(RrcUeContext &ue)
{
    auto &session = ue.measurements;
    auto now = utils::CurrentTimeMillis();
    if (session.deadline && now >= session.deadline && session.current.attempt == MeasurementSession::MAX_ATTEMPTS)
        m_logger->warn("UE[%d] %s timed out after %d attempts", ue.ueId,
                       session.current.target.isCgi() ? "reportCGI" : "A4 configuration", session.current.attempt);
    auto scheduled = session.wakeAt;
    if (auto request = session.next(now))
        configureMeasurements(ue, *request);
    else if (session.wakeAt && session.wakeAt != scheduled)
        setTimerAbsolute(TIMER_ID_MEASUREMENT, session.wakeAt);
}

void GnbRrcTask::receiveMeasComplete(int ueId, const ASN_RRC_RRCReconfigurationComplete &msg)
{
    auto *ue = tryFindUe(ueId);
    if (ue && msg.criticalExtensions.present ==
                  ASN_RRC_RRCReconfigurationComplete__criticalExtensions_PR_rrcReconfigurationComplete)
        ue->measurements.acknowledge(msg.rrc_TransactionIdentifier, utils::CurrentTimeMillis());
}

static bool PowerOnly(const ASN_RRC_MeasResultNR &nr)
{
    const auto &cell = nr.measResult.cellResults;
    const auto *ssb = cell.resultsSSB_Cell;
    return ssb && ssb->rsrp && !ssb->rsrq && !ssb->sinr && !cell.resultsCSI_RS_Cell && !nr.measResult.rsIndexResults &&
           !nr.ext1;
}

static bool ReadCgi(const ASN_RRC_MeasResultNR &nr, const GnbConfig &serving, Neighbor &result)
{
    auto *cgi = nr.ext1 ? nr.ext1->cgi_Info : nullptr;
    if (!cgi || cgi->noSIB1 || !cgi->plmn_IdentityInfoList || cgi->plmn_IdentityInfoList->list.count != 1 ||
        nr.measResult.cellResults.resultsSSB_Cell || nr.measResult.cellResults.resultsCSI_RS_Cell ||
        nr.measResult.rsIndexResults)
        return false;
    auto *info = cgi->plmn_IdentityInfoList->list.array[0];
    if (!info->trackingAreaCode || info->plmn_IdentityList.list.count != 1 ||
        !info->plmn_IdentityList.list.array[0]->mcc)
        return false;
    auto plmn = asn::rrc::GetPlmnId(*info->plmn_IdentityList.list.array[0]);
    auto nci = asn::GetBitStringLong<36>(info->cellIdentity);
    if (!plmn.hasValue() || (plmn == serving.plmn && nci == serving.nci))
        return false;
    result.identity = GlobalNci{plmn, nci};
    result.tac = asn::GetBitStringInt<24>(*info->trackingAreaCode);
    result.pci = *nr.physCellId;
    return true;
}

void GnbRrcTask::receiveMeasurement(int ueId, const ASN_RRC_MeasurementReport &msg, const OctetString &wire)
{
    auto *ue = tryFindUe(ueId);
    auto now = utils::CurrentTimeMillis();
    auto &ext = msg.criticalExtensions;
    if (!ue || !ue->measurements.configured ||
        ext.present != ASN_RRC_MeasurementReport__criticalExtensions_PR_measurementReport)
        return;
    auto &ies = *ext.choice.measurementReport;
    auto &results = ies.measResults;
    int object = (results.measId + 1) / 2;
    bool cgi = results.measId % 2 == 0;
    const auto &profile = m_config->measurements;
    if (object < 1 || object > static_cast<int>(profile.frequencies.size()))
        return;
    int arfcn = profile.frequencies[object - 1];
    auto &serving = results.measResultServingMOList.list;
    auto *neigh = results.measResultNeighCells;
    if (ies.lateNonCriticalExtension || ies.nonCriticalExtension || results.ext1 || serving.count != 1 ||
        serving.array[0]->servCellId != 0 || serving.array[0]->measResultBestNeighCell || !neigh ||
        neigh->present != ASN_RRC_MeasResults__measResultNeighCells_PR_measResultListNR)
        return;
    const auto &pcell = serving.array[0]->measResultServingCell;
    auto &list = neigh->choice.measResultListNR->list;
    if (!PowerOnly(pcell) || pcell.physCellId || list.count < 1 || list.count > (cgi ? 1 : meas::MAX_CELLS))
        return;

    std::ostringstream row;
    row << "{\"sequence\":" << m_reportSequence + 1 << ",\"received_ms\":" << now << ",\"ue_id\":" << ueId
        << ",\"meas_id\":" << results.measId << ",\"report\":\"" << (cgi ? "reportCGI" : "A4")
        << "\",\"object_ssb_arfcn\":" << arfcn
        << ",\"serving_ss_rsrp_range\":" << *pcell.measResult.cellResults.resultsSSB_Cell->rsrp << ",\"neighbors\":[";
    std::vector<int> pcis;
    Neighbor neighbor{};
    bool aboveThreshold = false;
    for (int i = 0; i < list.count; ++i)
    {
        const auto &nr = *list.array[i];
        if (!nr.physCellId || std::find(pcis.begin(), pcis.end(), *nr.physCellId) != pcis.end() ||
            (arfcn == m_config->ssb.arfcn && *nr.physCellId == m_config->ssb.pci))
            return;
        pcis.push_back(*nr.physCellId);
        row << (i ? "," : "") << "{\"pci\":" << *nr.physCellId;
        if (cgi)
        {
            if (!ue->measurements.acceptsCgi(results.measId, *nr.physCellId, now) || !ReadCgi(nr, *m_config, neighbor))
                return;
            neighbor.arfcn = arfcn;
            neighbor.lastSeen = now;
            row << ",\"plmn\":" << ToJson(neighbor.identity.plmn).dumpJson() << ",\"nci\":" << neighbor.identity.nci
                << ",\"tac\":" << neighbor.tac;
        }
        else
        {
            if (!PowerOnly(nr))
                return;
            auto range = *nr.measResult.cellResults.resultsSSB_Cell->rsrp;
            // Other cells in the triggered list can still be inside the hysteresis band.
            aboveThreshold |= range == 127 || 2 * (range - 157 - profile.thresholdDbm) > profile.hysteresisHalfDb;
            row << ",\"ss_rsrp_range\":" << range;
        }
        row << "}";
    }
    row << "],\"ul_dcch_uper_hex\":\"" << wire.toHexString() << "\"}";
    // nr-cli has an 8192-byte receive buffer. Bound both memory and the snapshot.
    if ((!cgi && !aboveThreshold) || row.str().size() > 900)
        return;
    ++m_reportSequence;
    if (m_reports.size() == 8)
        m_reports.pop_front();
    m_reports.push_back(row.str());

    if (cgi)
    {
        m_neighbors.observe(neighbor);
        ue->measurements.completeCgi(now);
    }
    else
        ue->measurements.enqueue(object, pcis, now);
    advanceMeasurements(*ue);
}

std::string GnbRrcTask::measurementHistory() const
{
    int configured = 0;
    for (const auto &entry : m_ueCtx)
        configured += entry.second.measurements.configured;
    std::ostringstream out;
    out << "{\"source\":\"ueransim.gnb.rrc.ul-dcch\",\"simulated_rls\":true,\"configured_ues\":" << configured
        << ",\"reports\":[";
    for (size_t i = 0; i < m_reports.size(); ++i)
        out << (i ? "," : "") << m_reports[i];
    out << "]}";
    return out.str();
}

std::string GnbRrcTask::neighbors() const
{
    std::ostringstream out;
    out << "{\"source\":\"reportCGI\",\"simulated_rls\":true,\"neighbors\":[";
    bool first = true;
    for (const auto &cell : m_neighbors.entries())
    {
        out << (first ? "" : ",") << "{\"plmn\":" << ToJson(cell.identity.plmn).dumpJson()
            << ",\"nci\":" << cell.identity.nci << ",\"tac\":" << cell.tac << ",\"ssb_arfcn\":" << cell.arfcn
            << ",\"pci\":" << cell.pci << ",\"last_seen_ms\":" << cell.lastSeen << "}";
        first = false;
    }
    out << "]}";
    return out.str();
}
} // namespace nr::gnb
