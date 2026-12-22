#include <ext/doctest/doctest.h>
#include <lib/asn/rrc.hpp>
#include <lib/rrc/encode.hpp>
#include <ue/rrc/measurement.hpp>
#include <ue/types.hpp>

#include <asn/rrc/ASN_RRC_CGI-InfoNR.h>
#include <asn/rrc/ASN_RRC_MeasQuantityResults.h>
#include <asn/rrc/ASN_RRC_MeasResultListNR.h>
#include <asn/rrc/ASN_RRC_MeasResultNR.h>
#include <asn/rrc/ASN_RRC_MeasurementReport-IEs.h>
#include <asn/rrc/ASN_RRC_MeasurementReport.h>
#include <asn/rrc/ASN_RRC_PLMN-IdentityInfo.h>
#include <asn/rrc/ASN_RRC_PLMN-IdentityInfoList.h>

TEST_CASE("ue/rrc/measurement: UL-DCCH A4 carries power and reportCGI carries the observed SIB1 identity")
{
    nr::ue::UeCellDesc serving{}, cell{};
    serving.dbm = -52;
    cell.dbm = -83;
    cell.ssb = {1007, 632640};
    cell.sib1.plmn = {1, 1, true};
    cell.sib1.nci = 0xFFFFFFFFFLL;
    cell.sib1.tac = 0xFFFFFF;
    cell.sib1.operatorReserved = true;

    auto &desc = asn_DEF_ASN_RRC_UL_DCCH_Message;
    for (bool cgi : {false, true})
    {
        auto *msg = nr::ue::NewMeasurementReport({8, cgi ? cell.ssb.pci : -1}, serving, {&cell});
        auto wire = rrc::encode::EncodeS(desc, msg);
        asn::Free(desc, msg);
        auto *decoded = rrc::encode::Decode<ASN_RRC_UL_DCCH_Message>(desc, wire);
        REQUIRE(decoded);
        auto *report = decoded->message.choice.c1->choice.measurementReport;
        const auto &results = report->criticalExtensions.choice.measurementReport->measResults;
        CHECK_EQ(results.measId, cgi ? 16 : 15);
        const auto &cells = results.measResultNeighCells->choice.measResultListNR->list;
        REQUIRE_EQ(cells.count, 1);
        const auto &neighbor = *cells.array[0];
        CHECK_EQ(*neighbor.physCellId, 1007);
        auto *power = neighbor.measResult.cellResults.resultsSSB_Cell;
        if (cgi)
        {
            CHECK_FALSE(power);
            REQUIRE(neighbor.ext1);
            const auto &info = *neighbor.ext1->cgi_Info->plmn_IdentityInfoList->list.array[0];
            CHECK_EQ(asn::rrc::GetPlmnId(*info.plmn_IdentityList.list.array[0]), cell.sib1.plmn);
            CHECK_EQ(asn::GetBitStringLong<36>(info.cellIdentity), cell.sib1.nci);
            CHECK_EQ(asn::GetBitStringInt<24>(*info.trackingAreaCode), cell.sib1.tac);
            CHECK_EQ(info.cellReservedForOperatorUse, ASN_RRC_PLMN_IdentityInfo__cellReservedForOperatorUse_reserved);
        }
        else
        {
            REQUIRE(power);
            CHECK_EQ(*power->rsrp, 74);
            CHECK_FALSE(neighbor.ext1);
        }
        asn::Free(desc, decoded);
    }
}
