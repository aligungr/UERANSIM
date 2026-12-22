#pragma once

#include <lib/rrc/measurement.hpp>

struct ASN_RRC_UL_DCCH_Message;

namespace nr::ue
{
struct UeCellDesc;

ASN_RRC_UL_DCCH_Message *NewMeasurementReport(rrc::measurement::Target target, const UeCellDesc &serving,
                                              const std::vector<const UeCellDesc *> &cells);
} // namespace nr::ue
