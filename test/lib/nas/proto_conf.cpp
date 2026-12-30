//
// This file is a part of UERANSIM project.
// Copyright (c) 2027 ALİ GÜNGÖR.
//
// https://github.com/aligungr/UERANSIM/
// See README, LICENSE, and CONTRIBUTING files for licensing details.
//

#include <memory>
#include <string>

#include <ext/doctest/doctest.h>
#include <lib/nas/proto_conf.hpp>
#include <utils/octet_string.hpp>

static std::string Hex(const std::string &hex)
{
    return OctetString::FromHex(hex).toHexString();
}

static std::unique_ptr<nas::ProtocolConfigurationOptions> Decode(const std::string &hex, bool isUplink)
{
    auto data = OctetString::FromHex(hex);
    return nas::ProtocolConfigurationOptions::Decode(data.data(), static_cast<size_t>(data.length()), isUplink);
}

TEST_CASE("lib/nas/proto_conf: containers with a two-octet length are decoded as such (TS 24.008 10.5.6.3)")
{
    // Network to MS: DNS server security information (0031H), ECS address (0032H) and Service-level-AA container
    // (0041H), each with a two-octet length, then a P-CSCF IPv4 address (000CH) with a one-octet length.
    auto pco = Decode("0031000301c000"
                      "00320002abcd"
                      "00410001ff"
                      "000c040a2d0001",
                      false);
    REQUIRE_EQ(pco->additionalParams.size(), 4u);
    CHECK_EQ(pco->additionalParams[0]->content.toHexString(), Hex("01c000"));
    CHECK_EQ(pco->additionalParams[1]->content.toHexString(), Hex("abcd"));
    CHECK_EQ(pco->additionalParams[2]->content.toHexString(), Hex("ff"));
    CHECK(pco->additionalParams[3]->id == nas::EProtocolConfigId::CONT_ID_DOWN_P_CSCF_IPV4_ADDRESS);
    CHECK_EQ(pco->additionalParams[3]->content.toHexString(), Hex("0a2d0001"));

    // MS to network, 0031H has a one-octet length, 0041H a two-octet one.
    pco = Decode("003100"
                 "00410001ff",
                 true);
    REQUIRE_EQ(pco->additionalParams.size(), 2u);
    CHECK_EQ(pco->additionalParams[1]->content.toHexString(), Hex("ff"));
}
