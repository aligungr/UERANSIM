#include "measurement.hpp"
#include <algorithm>
#include <array>
#include <lib/rrc/encode.hpp>

#include <asn/rrc/ASN_RRC_EventTriggerConfig.h>
#include <asn/rrc/ASN_RRC_MeasConfig.h>
#include <asn/rrc/ASN_RRC_MeasIdToAddMod.h>
#include <asn/rrc/ASN_RRC_MeasIdToAddModList.h>
#include <asn/rrc/ASN_RRC_MeasIdToRemoveList.h>
#include <asn/rrc/ASN_RRC_MeasObjectNR.h>
#include <asn/rrc/ASN_RRC_MeasObjectToAddMod.h>
#include <asn/rrc/ASN_RRC_MeasObjectToAddModList.h>
#include <asn/rrc/ASN_RRC_QuantityConfig.h>
#include <asn/rrc/ASN_RRC_QuantityConfigNR.h>
#include <asn/rrc/ASN_RRC_RRCReconfiguration-IEs.h>
#include <asn/rrc/ASN_RRC_RRCReconfiguration.h>
#include <asn/rrc/ASN_RRC_ReportCGI.h>
#include <asn/rrc/ASN_RRC_ReportConfigNR.h>
#include <asn/rrc/ASN_RRC_ReportConfigToAddMod.h>
#include <asn/rrc/ASN_RRC_ReportConfigToAddModList.h>
#include <asn/rrc/ASN_RRC_SSB-ConfigMobility.h>
#include <asn/rrc/ASN_RRC_SSB-MTC.h>

namespace rrc::measurement
{
// Ordered as TimeToTrigger in the NR RRC ASN.1 module.
static constexpr std::array<int, 16> TTT_MS{0,   40,  64,  80,  100,  128,  160,  256,
                                            320, 480, 512, 640, 1024, 1280, 2560, 5120};

bool Profile::valid() const
{
    if (frequencies.empty() || frequencies.size() > MAX_OBJECTS || thresholdDbm < -156 || thresholdDbm > -30 ||
        hysteresisHalfDb < 0 || hysteresisHalfDb > 30 ||
        std::find(TTT_MS.begin(), TTT_MS.end(), timeToTriggerMs) == TTT_MS.end())
        return false;
    for (int arfcn : frequencies)
        if (arfcn < 0 || arfcn > 3279165 || std::count(frequencies.begin(), frequencies.end(), arfcn) != 1)
            return false;
    return true;
}

int Profile::objectId(int arfcn) const
{
    auto it = std::find(frequencies.begin(), frequencies.end(), arfcn);
    return it == frequencies.end() ? 0 : static_cast<int>(it - frequencies.begin()) + 1;
}

bool A4State::update(const Profile &profile, int dbm, int64_t now)
{
    int delta = 2 * (dbm - profile.thresholdDbm);
    bool change = inside ? delta < -profile.hysteresisHalfDb : delta > profile.hysteresisHalfDb;
    if (!change)
    {
        deadline = 0;
        return false;
    }
    if (!deadline)
        deadline = now + profile.timeToTriggerMs;
    if (now < deadline)
        return false;
    deadline = 0;
    inside = !inside;
    return inside; // reportOnLeave is false
}

static void AddId(ASN_RRC_MeasConfig &cfg, Target target)
{
    auto *id = asn::New<ASN_RRC_MeasIdToAddMod>();
    asn::SequenceAdd(*cfg.measIdToAddModList, id);
    id->measId = target.measId();
    id->reportConfigId = target.isCgi() ? 2 : 1;
    id->measObjectId = target.objectId;
}

static void AddObject(ASN_RRC_MeasConfig &cfg, int objectId, int arfcn)
{
    AddId(cfg, Target{objectId});
    auto *item = asn::New<ASN_RRC_MeasObjectToAddMod>();
    asn::SequenceAdd(*cfg.measObjectToAddModList, item);
    item->measObjectId = objectId;
    item->measObject.present = ASN_RRC_MeasObjectToAddMod__measObject_PR_measObjectNR;
    auto *nr = item->measObject.choice.measObjectNR = asn::New<ASN_RRC_MeasObjectNR>();
    asn::MakeNew(nr->ssbFrequency);
    *nr->ssbFrequency = arfcn;
    asn::MakeNew(nr->ssbSubcarrierSpacing);
    // The simulated profile uses the 30/120 kHz pair advertised by the MIB.
    *nr->ssbSubcarrierSpacing = arfcn < 2016667 ? ASN_RRC_SubcarrierSpacing_kHz30 : ASN_RRC_SubcarrierSpacing_kHz120;
    asn::MakeNew(nr->smtc1);
    nr->smtc1->periodicityAndOffset.present = ASN_RRC_SSB_MTC__periodicityAndOffset_PR_sf20;
    nr->smtc1->periodicityAndOffset.choice.sf20 = 0;
    nr->smtc1->duration = ASN_RRC_SSB_MTC__duration_sf5;
    asn::MakeNew(nr->referenceSignalConfig.ssb_ConfigMobility);
    nr->quantityConfigIndex = 1;
}

static void AddQuantity(ASN_RRC_MeasConfig &cfg)
{
    asn::MakeNew(cfg.quantityConfig);
    asn::MakeNew(cfg.quantityConfig->quantityConfigNR_List);
    auto *quantity = asn::New<ASN_RRC_QuantityConfigNR>();
    asn::SequenceAdd(*cfg.quantityConfig->quantityConfigNR_List, quantity);
    auto &filter = quantity->quantityConfigCell.ssb_FilterConfig.filterCoefficientRSRP;
    asn::MakeNew(filter);
    *filter = ASN_RRC_FilterCoefficient_fc0; // Use the latest sample, no L3 smoothing.
}

ASN_RRC_RRCReconfiguration *NewConfig(int tid, const Profile &profile, Target target, int previousCgi)
{
    auto *msg = asn::New<ASN_RRC_RRCReconfiguration>();
    msg->rrc_TransactionIdentifier = tid;
    msg->criticalExtensions.present = ASN_RRC_RRCReconfiguration__criticalExtensions_PR_rrcReconfiguration;
    auto *ies = msg->criticalExtensions.choice.rrcReconfiguration = asn::New<ASN_RRC_RRCReconfiguration_IEs>();
    auto *cfg = ies->measConfig = asn::New<ASN_RRC_MeasConfig>();
    asn::MakeNew(cfg->measIdToAddModList);

    asn::MakeNew(cfg->reportConfigToAddModList);
    auto *report = asn::New<ASN_RRC_ReportConfigToAddMod>();
    asn::SequenceAdd(*cfg->reportConfigToAddModList, report);
    report->reportConfigId = target.isCgi() ? 2 : 1;
    report->reportConfig.present = ASN_RRC_ReportConfigToAddMod__reportConfig_PR_reportConfigNR;
    asn::MakeNew(report->reportConfig.choice.reportConfigNR);
    auto &type = report->reportConfig.choice.reportConfigNR->reportType;
    if (target.isCgi())
    {
        if (previousCgi && previousCgi != target.measId())
        {
            asn::MakeNew(cfg->measIdToRemoveList);
            auto *old = asn::New<ASN_RRC_MeasId_t>();
            *old = previousCgi;
            asn::SequenceAdd(*cfg->measIdToRemoveList, old);
        }
        AddId(*cfg, target);
        type.present = ASN_RRC_ReportConfigNR__reportType_PR_reportCGI;
        asn::MakeNew(type.choice.reportCGI);
        type.choice.reportCGI->cellForWhichToReportCGI = target.pci;
    }
    else
    {
        asn::MakeNew(cfg->measObjectToAddModList);
        int id = 1;
        for (int arfcn : profile.frequencies)
            AddObject(*cfg, id++, arfcn);
        AddQuantity(*cfg);
        type.present = ASN_RRC_ReportConfigNR__reportType_PR_eventTriggered;
        auto *event = type.choice.eventTriggered = asn::New<ASN_RRC_EventTriggerConfig>();
        event->eventId.present = ASN_RRC_EventTriggerConfig__eventId_PR_eventA4;
        asn::MakeNew(event->eventId.choice.eventA4);
        auto &a4 = *event->eventId.choice.eventA4;
        a4.a4_Threshold.present = ASN_RRC_MeasTriggerQuantity_PR_rsrp;
        a4.a4_Threshold.choice.rsrp = profile.thresholdDbm + 156;
        a4.hysteresis = profile.hysteresisHalfDb;
        a4.timeToTrigger = std::find(TTT_MS.begin(), TTT_MS.end(), profile.timeToTriggerMs) - TTT_MS.begin();
        event->rsType = ASN_RRC_NR_RS_Type_ssb;
        event->reportQuantityCell.rsrp = true;
        event->maxReportCells = MAX_CELLS;
        event->reportInterval = ASN_RRC_ReportInterval_ms2048;
        event->reportAmount = ASN_RRC_EventTriggerConfig__reportAmount_r1;
    }
    return msg;
}

bool ReadConfig(const ASN_RRC_RRCReconfiguration &msg, Profile &profile, Target &target)
{
    auto &ext = msg.criticalExtensions;
    if (ext.present != ASN_RRC_RRCReconfiguration__criticalExtensions_PR_rrcReconfiguration)
        return false;
    auto *cfg = ext.choice.rrcReconfiguration->measConfig;
    if (!cfg || !cfg->reportConfigToAddModList || cfg->reportConfigToAddModList->list.count != 1)
        return false;
    auto &report = cfg->reportConfigToAddModList->list.array[0]->reportConfig;
    if (report.present != ASN_RRC_ReportConfigToAddMod__reportConfig_PR_reportConfigNR)
        return false;
    auto &type = report.choice.reportConfigNR->reportType;
    Profile next;
    Target request;
    int previousCgi = 0;
    if (type.present == ASN_RRC_ReportConfigNR__reportType_PR_reportCGI)
    {
        if (!cfg->measIdToAddModList || cfg->measIdToAddModList->list.count != 1)
            return false;
        request.objectId = cfg->measIdToAddModList->list.array[0]->measObjectId;
        request.pci = type.choice.reportCGI->cellForWhichToReportCGI;
        if (request.objectId < 1 || request.objectId > static_cast<int>(profile.frequencies.size()))
            return false;
        if (cfg->measIdToRemoveList)
        {
            if (cfg->measIdToRemoveList->list.count != 1)
                return false;
            previousCgi = *cfg->measIdToRemoveList->list.array[0];
            if (previousCgi < 2 || previousCgi % 2 || previousCgi > 2 * static_cast<int>(profile.frequencies.size()))
                return false;
        }
    }
    else
    {
        if (type.present != ASN_RRC_ReportConfigNR__reportType_PR_eventTriggered ||
            type.choice.eventTriggered->eventId.present != ASN_RRC_EventTriggerConfig__eventId_PR_eventA4 ||
            !cfg->measObjectToAddModList || cfg->measObjectToAddModList->list.count > MAX_OBJECTS)
            return false;
        const auto &a4 = *type.choice.eventTriggered->eventId.choice.eventA4;
        if (a4.a4_Threshold.present != ASN_RRC_MeasTriggerQuantity_PR_rsrp || a4.timeToTrigger < 0 ||
            a4.timeToTrigger >= static_cast<long>(TTT_MS.size()))
            return false;
        next.thresholdDbm = a4.a4_Threshold.choice.rsrp - 156;
        next.hysteresisHalfDb = a4.hysteresis;
        next.timeToTriggerMs = TTT_MS[a4.timeToTrigger];
        const auto &objects = cfg->measObjectToAddModList->list;
        for (int i = 0; i < objects.count; ++i)
        {
            const auto &obj = objects.array[i]->measObject;
            if (obj.present != ASN_RRC_MeasObjectToAddMod__measObject_PR_measObjectNR ||
                !obj.choice.measObjectNR->ssbFrequency)
                return false;
            next.frequencies.push_back(*obj.choice.measObjectNR->ssbFrequency);
        }
        if (!next.valid())
            return false;
    }
    // Support exactly these two configurations. Check all IDs, trigger parameters,
    // object references and absence of unrelated RRC operations before acknowledging.
    auto *expected = NewConfig(msg.rrc_TransactionIdentifier, request.isCgi() ? profile : next, request, previousCgi);
    auto &desc = asn_DEF_ASN_RRC_RRCReconfiguration;
    auto encoded = encode::EncodeS(desc, expected);
    asn::Free(desc, expected);
    if (!encoded.length() || !(encoded == encode::EncodeS(desc, &msg)))
        return false;
    if (!request.isCgi())
        profile = std::move(next);
    target = request;
    return true;
}
} // namespace rrc::measurement
