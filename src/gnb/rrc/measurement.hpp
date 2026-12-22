#pragma once

#include <algorithm>
#include <optional>
#include <vector>

#include <lib/rrc/measurement.hpp>
#include <utils/common_types.hpp>

namespace nr::gnb
{

// Serialize reportCGI requests per connection. Only an acknowledged transaction
// can accept a CGI response, and only for the requested frequency and PCI.
struct MeasurementSession
{
    using Target = rrc::measurement::Target;
    static constexpr int MAX_ATTEMPTS = 3;
    static constexpr int64_t CGI_REFRESH_MS = 10000;

    struct Request
    {
        Target target{};
        int attempt{1};
        int64_t readyAt{};
    };

    struct Observation
    {
        Target target;
        std::optional<int64_t> confirmedAt{};
    };

    bool configured{};
    int pendingTid{-1};
    int64_t deadline{};
    Request current{};
    int previousCgiId{};
    std::vector<Request> pending{};
    std::vector<Observation> reported{};
    int64_t wakeAt{};

    void begin(Request request, int tid, int64_t expiry)
    {
        current = request;
        pendingTid = tid;
        deadline = expiry;
    }

    bool acknowledge(int tid, int64_t now)
    {
        if (pendingTid < 0 || pendingTid != tid || now >= deadline)
            return false;
        pendingTid = -1;
        if (!current.target.isCgi())
        {
            configured = true;
            deadline = 0;
        }
        return true;
    }

    bool acceptsCgi(int measId, int pci, int64_t now) const
    {
        const auto &target = current.target;
        return configured && target.isCgi() && pendingTid < 0 && now < deadline && target.measId() == measId &&
               target.pci == pci;
    }

    void enqueue(int objectId, const std::vector<int> &pcis, int64_t now)
    {
        // An A4 report includes earlier entrants. Keep the retry budget for work
        // still in the list and forget confirmations when a PCI disappears.
        auto removed = [&](Target t) {
            return t.objectId == objectId && std::find(pcis.begin(), pcis.end(), t.pci) == pcis.end();
        };
        pending.erase(
            std::remove_if(pending.begin(), pending.end(), [&](const Request &r) { return removed(r.target); }),
            pending.end());
        reported.erase(
            std::remove_if(reported.begin(), reported.end(), [&](const Observation &c) { return removed(c.target); }),
            reported.end());

        // With no new PCI in the list, any of them could have re-entered with
        // a new identity. Otherwise coalesce recent confirmations, but still
        // recheck them later in case PCI reuse coincided with a new arrival.
        auto previous = [&](int pci) {
            return std::find_if(reported.begin(), reported.end(), [&](const Observation &c) {
                return c.target.objectId == objectId && c.target.pci == pci;
            });
        };
        bool newPci = std::any_of(pcis.begin(), pcis.end(), [&](int pci) { return previous(pci) == reported.end(); });
        for (int pci : pcis)
        {
            auto last = previous(pci);
            int64_t readyAt = 0;
            if (last == reported.end())
                reported.push_back({{objectId, pci}});
            else if (newPci && last->confirmedAt && now < *last->confirmedAt + CGI_REFRESH_MS)
                readyAt = *last->confirmedAt + CGI_REFRESH_MS;

            auto matches = [&](const Request &r) { return r.target.objectId == objectId && r.target.pci == pci; };
            auto queued = std::find_if(pending.begin(), pending.end(), matches);
            if (matches(current))
                current.attempt = 1; // A fresh A4 can arrive during the last attempt.
            else if (queued != pending.end())
                queued->readyAt = std::min(queued->readyAt, readyAt);
            else
                pending.push_back({{objectId, pci}, 1, readyAt});
        }
    }

    void completeCgi(int64_t now)
    {
        for (auto &entry : reported)
            if (entry.target.objectId == current.target.objectId && entry.target.pci == current.target.pci)
                entry.confirmedAt = now;
        finish();
    }

    // An empty optional means idle; a request without a PCI configures A4.
    std::optional<Request> next(int64_t now)
    {
        wakeAt = 0;
        if (deadline && now >= deadline)
        {
            auto expired = current;
            finish();
            if (expired.attempt < MAX_ATTEMPTS)
            {
                ++expired.attempt;
                if (!expired.target.isCgi())
                    return expired;
                pending.push_back(expired); // Give other targets a turn before retrying.
            }
        }
        if (!configured || deadline || pending.empty())
            return std::nullopt;
        auto ready = std::find_if(pending.begin(), pending.end(), [now](const Request &r) { return r.readyAt <= now; });
        if (ready == pending.end())
        {
            wakeAt = pending.front().readyAt;
            for (const auto &item : pending)
                wakeAt = std::min(wakeAt, item.readyAt);
            return std::nullopt;
        }
        auto request = *ready;
        pending.erase(ready);
        return request;
    }

  private:
    void finish()
    {
        current = {};
        pendingTid = -1;
        deadline = 0;
    }
};

// The most recent CGI-confirmed observations of this serving gNB, keyed by
// global identity. Multiple UEs observing the same neighbor refresh one entry.
struct Neighbor
{
    GlobalNci identity;
    int tac{};
    int arfcn{};
    int pci{};
    int64_t lastSeen{};
};

class NeighborTable
{
    std::vector<Neighbor> m_entries{};

  public:
    static constexpr int MAX_ENTRIES = 32;

    void observe(const Neighbor &cell)
    {
        auto match = std::find_if(m_entries.begin(), m_entries.end(),
                                  [&](const Neighbor &entry) { return cell.identity == entry.identity; });
        if (match != m_entries.end())
            m_entries.erase(match);
        else if (m_entries.size() == MAX_ENTRIES)
            m_entries.erase(m_entries.begin());
        m_entries.push_back(cell);
    }

    const std::vector<Neighbor> &entries() const
    {
        return m_entries;
    }
};
} // namespace nr::gnb
