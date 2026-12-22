#include <ext/doctest/doctest.h>
#include <gnb/rrc/measurement.hpp>
#include <lib/app/cli_cmd.hpp>

using namespace nr::gnb;

TEST_CASE("gnb/rrc/measurement: CLI distinguishes report history and confirmed neighbors")
{
    std::string error, output;
    auto reports = app::ParseGnbCliCommand({"meas-reports"}, error, output);
    REQUIRE(reports);
    CHECK_EQ(reports->present, app::GnbCliCommand::MEAS_REPORTS);
    auto neighbors = app::ParseGnbCliCommand({"neighbors"}, error, output);
    REQUIRE(neighbors);
    CHECK_EQ(neighbors->present, app::GnbCliCommand::NEIGHBORS);
}

TEST_CASE("gnb/rrc/measurement: only a timely completion enables A4")
{
    MeasurementSession ue;
    ue.begin({}, 2, 100);
    CHECK_FALSE(ue.acknowledge(1, 50));
    CHECK_FALSE(ue.acknowledge(2, 100));
    auto retry = ue.next(100);
    REQUIRE(retry);
    CHECK_FALSE(retry->target.isCgi());
    CHECK_FALSE(ue.configured);
    CHECK_EQ(ue.pendingTid, -1);
    ue.begin(*retry, 3, 200);
    CHECK_FALSE(ue.acknowledge(2, 105));
    CHECK(ue.acknowledge(3, 110));
    CHECK(ue.configured);
    CHECK_FALSE(ue.next(200));
}

TEST_CASE("gnb/rrc/measurement: missing CGI advances the queue and reused PCI stays frequency-specific")
{
    MeasurementSession ue;
    ue.begin({}, 1, 100);
    REQUIRE(ue.acknowledge(1, 50));
    ue.enqueue(1, {77, 88}, 55);
    ue.enqueue(2, {77}, 55);
    auto first = ue.next(60);
    REQUIRE(first);
    REQUIRE_EQ(first->target.pci, 77);
    ue.begin(*first, 2, 160);
    CHECK_FALSE(ue.acceptsCgi(2, 77, 70));
    REQUIRE(ue.acknowledge(2, 80));
    CHECK_FALSE(ue.acceptsCgi(4, 77, 85));
    CHECK_FALSE(ue.acceptsCgi(2, 88, 85));
    CHECK(ue.acceptsCgi(2, 77, 85));
    ue.enqueue(1, {77, 88}, 150); // re-reported while 77 is in flight
    CHECK_FALSE(ue.next(159));
    CHECK_FALSE(ue.acceptsCgi(2, 77, 160));
    auto second = ue.next(160);
    REQUIRE(second);
    REQUIRE_EQ(second->target.pci, 88);
    ue.begin(*second, 3, 260);
    auto third = ue.next(260); // no completion either
    REQUIRE(third);
    REQUIRE_EQ(third->target.pci, 77);
    REQUIRE_EQ(third->target.objectId, 2);
    ue.begin(*third, 0, 360);
    CHECK_FALSE(ue.acknowledge(3, 270));
    REQUIRE(ue.acknowledge(0, 280));
    CHECK_FALSE(ue.acceptsCgi(2, 77, 290));
    CHECK(ue.acceptsCgi(4, 77, 290));
    ue.completeCgi(290);
    CHECK_FALSE(ue.acceptsCgi(4, 77, 301));
    for (int pci : {77, 88})
    {
        auto retry = ue.next(310);
        REQUIRE(retry);
        CHECK_EQ(retry->attempt, 2);
        CHECK_EQ(retry->target.objectId, 1);
        CHECK_EQ(retry->target.pci, pci);
        ue.begin(*retry, 1, 410);
        REQUIRE(ue.acknowledge(1, 320));
        REQUIRE(ue.acceptsCgi(2, pci, 330));
        ue.completeCgi(330);
    }
    CHECK_FALSE(ue.next(420));
}

TEST_CASE("gnb/rrc/measurement: repeated loss exhausts both retry budgets")
{
    for (bool cgi : {false, true})
    {
        MeasurementSession ue;
        ue.configured = cgi;
        MeasurementSession::Request first;
        if (cgi)
            first.target = {1, 33};
        ue.begin(first, 1, 100);
        for (int attempt = 2; attempt <= MeasurementSession::MAX_ATTEMPTS; ++attempt)
        {
            auto retry = ue.next(100 * (attempt - 1));
            REQUIRE(retry);
            CHECK_EQ(retry->attempt, attempt);
            CHECK_EQ(retry->target.isCgi(), cgi);
            ue.begin(*retry, attempt % 4, 100 * attempt);
        }
        CHECK_FALSE(ue.next(1000));
        CHECK_FALSE(ue.next(2000));
        CHECK_EQ(ue.deadline, 0);
        CHECK_EQ(ue.pendingTid, -1);
    }
}

TEST_CASE("gnb/rrc/measurement: recent CGI reduces work on new arrivals without hiding re-entry")
{
    MeasurementSession ue;
    ue.configured = true;
    ue.enqueue(1, {33}, 10);
    auto request = ue.next(10);
    REQUIRE(request);
    ue.begin(*request, 0, 110);
    REQUIRE(ue.acknowledge(0, 20));
    ue.completeCgi(30);
    ue.enqueue(1, {33, 34}, 40);
    auto fresh = ue.next(40);
    REQUIRE(fresh);
    CHECK_EQ(fresh->target.pci, 34);
    ue.begin(*fresh, 1, 140);
    REQUIRE(ue.acknowledge(1, 50));
    ue.completeCgi(60);
    CHECK_FALSE(ue.next(60));
    CHECK_EQ(ue.wakeAt, 30 + MeasurementSession::CGI_REFRESH_MS);

    SUBCASE("simultaneous PCI reuse is rechecked even without another A4")
    {
        auto deferred = ue.next(ue.wakeAt);
        REQUIRE(deferred);
        CHECK_EQ(deferred->target.pci, 33);
    }
    SUBCASE("a re-entry with the same PCIs rechecks both immediately")
    {
        auto now = 30 + MeasurementSession::CGI_REFRESH_MS;
        ue.enqueue(1, {33, 34}, now); // 33 expired, 34 still recent
        auto first = ue.next(now);
        REQUIRE(first);
        CHECK_EQ(first->target.pci, 33);
        ue.begin(*first, 2, now + 100);
        REQUIRE(ue.acknowledge(2, now + 10));
        ue.completeCgi(now + 15);
        auto second = ue.next(now + 15);
        REQUIRE(second);
        CHECK_EQ(second->target.pci, 34);
    }
    SUBCASE("disappearing targets are removed before the timer fires")
    {
        ue.enqueue(1, {34}, 70);
        REQUIRE_EQ(ue.pending.size(), 1);
        CHECK_EQ(ue.pending.front().target.pci, 34);
    }
}

TEST_CASE("gnb/rrc/measurement: re-entry during the last attempt grants a bounded retry")
{
    MeasurementSession ue;
    ue.configured = true;
    ue.enqueue(1, {33}, 10);
    for (int i = 1; i <= MeasurementSession::MAX_ATTEMPTS; ++i)
    {
        auto request = ue.next(100 * (i - 1) + 10);
        REQUIRE(request);
        REQUIRE_EQ(request->attempt, i);
        ue.begin(*request, i % 4, 100 * i);
    }
    ue.enqueue(1, {33}, 290);
    CHECK_FALSE(ue.next(299));
    auto retry = ue.next(300);
    REQUIRE(retry);
    CHECK_EQ(retry->target.pci, 33);
    CHECK_EQ(retry->attempt, 2);
    ue.begin(*retry, 0, 400);
    auto last = ue.next(400);
    REQUIRE(last);
    CHECK_EQ(last->attempt, 3);
    ue.begin(*last, 1, 500);
    CHECK_FALSE(ue.next(500));
}

TEST_CASE("gnb/rrc/measurement: CGI observations merge by PLMN and 36-bit NCI with bounded history")
{
    NeighborTable table;
    Neighbor cell{{{1, 1, false}, 0x800000011LL}, 10, 632640, 77, 100};
    table.observe(cell);
    cell.pci = 15;
    cell.lastSeen = 200;
    table.observe(cell);
    REQUIRE_EQ(table.entries().size(), 1);
    CHECK_EQ(table.entries().back().pci, 15);
    cell.identity.plmn.mnc = 2;
    table.observe(cell);
    CHECK_EQ(table.entries().size(), 2);
    for (int i = 1; i <= NeighborTable::MAX_ENTRIES; ++i)
    {
        cell.identity.nci = i;
        table.observe(cell);
    }
    REQUIRE_EQ(table.entries().size(), NeighborTable::MAX_ENTRIES);
    CHECK_EQ(table.entries().front().identity.nci, 1);
}
