#pragma once

#include <SimCommon.h>

#include <algorithm>
#include <cstdint>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace rmt_sim
{

/// Ground-truth logical oracle for `ReplicatedMergeTree` simulation campaigns.
/// Tracks:
/// 1. Every acknowledged insert batch (key -> value, partition, block_id, quorum flag).
/// 2. Ambiguous insert batches (where Keeper injected `commit_then_drop` or connection loss ->
///    allowed to be either 0x or 1x, NEVER 2x, and MUST agree identically across ALL replicas!).
/// 3. Deduplicated retry attempts (same payload/block_id -> MUST appear at most 1x, never duplicated!).
/// 4. Mutations (`UPDATE val = val + delta WHERE ...`, `DELETE WHERE ...`) and partition ops
///    (`DROP PARTITION`, `REPLACE PARTITION`).
struct RmtLogicalRow
{
    int64_t part_key = 0;
    int64_t id = 0;
    int64_t val = 0;
    std::string tag;

    auto operator<=>(const RmtLogicalRow &) const = default;
};

struct RmtBatchRecord
{
    std::string batch_id;
    int64_t part_key = 0;
    std::vector<RmtLogicalRow> rows;
    bool acknowledged = false;
    bool ambiguous = false;
    bool quorum_acked = false;
};

class SimRmtOracle
{
public:
    void recordAckedBatch(const std::string & batch_id, int64_t part_key, const std::vector<RmtLogicalRow> & rows, bool quorum_acked = false)
    {
        std::lock_guard lock(mu);
        auto & rec = batches[batch_id];
        rec.batch_id = batch_id;
        rec.part_key = part_key;
        rec.rows = rows;
        rec.acknowledged = true;
        rec.ambiguous = false;
        rec.quorum_acked = rec.quorum_acked || quorum_acked;
    }

    void recordAmbiguousBatch(const std::string & batch_id, int64_t part_key, const std::vector<RmtLogicalRow> & rows)
    {
        std::lock_guard lock(mu);
        auto it = batches.find(batch_id);
        if (it != batches.end() && it->second.acknowledged)
            return;
        auto & rec = batches[batch_id];
        rec.batch_id = batch_id;
        rec.part_key = part_key;
        rec.rows = rows;
        rec.ambiguous = true;
    }

    void recordPartitionDrop(int64_t part_key)
    {
        std::lock_guard lock(mu);
        for (auto it = batches.begin(); it != batches.end(); )
        {
            if (it->second.part_key == part_key)
                it = batches.erase(it);
            else
                ++it;
        }
    }

    /// Verify replica convergence: ALL replicas must return byte-identical sorted result sets!
    static void verifyReplicaConvergence(
        const std::map<std::string, std::string> & replica_results,
        const std::string & context_label)
    {
        require(!replica_results.empty(), context_label + ": no replica results to verify");
        const auto & [first_name, first_data] = *replica_results.begin();
        for (const auto & [rname, rdata] : replica_results)
        {
            if (rdata != first_data)
            {
                std::ostringstream oss;
                oss << "RMT_CONVERGENCE_VIOLATION (" << context_label << "): replica '" << rname
                    << "' diverged from replica '" << first_name << "'!\n"
                    << "  " << first_name << " (" << first_data.size() << " bytes): " << first_data.substr(0, 300) << "\n"
                    << "  " << rname << " (" << rdata.size() << " bytes): " << rdata.substr(0, 300);
                throw std::runtime_error(oss.str());
            }
        }
    }

    /// Verify exact row-level durability & deduplication against the logical oracle:
    /// - Every row in an `acknowledged` batch MUST appear EXACTLY ONCE (no loss, no duplication!).
    /// - Every row in an `ambiguous` batch MUST appear either 0 times or 1 time (NEVER duplicated,
    ///   and all rows of the batch must be all-or-nothing!).
    /// - No unknown phantom rows may exist.
    void verifyExactRows(const std::vector<RmtLogicalRow> & actual_rows, const std::string & context_label) const
    {
        std::lock_guard lock(mu);

        std::map<std::tuple<int64_t, int64_t>, std::vector<RmtLogicalRow>> actual_by_key;
        for (const auto & r : actual_rows)
            actual_by_key[{r.part_key, r.id}].push_back(r);

        /// Check for duplicate keys (deduplication violation!)
        for (const auto & [k, vec] : actual_by_key)
        {
            if (vec.size() > 1)
            {
                throw std::runtime_error(
                    "RMT_DEDUP_VIOLATION (" + context_label + "): duplicate row for (part="
                    + std::to_string(std::get<0>(k)) + ", id=" + std::to_string(std::get<1>(k))
                    + "), count=" + std::to_string(vec.size()));
            }
        }

        std::set<std::tuple<int64_t, int64_t>> known_keys;
        for (const auto & [bid, batch] : batches)
        {
            size_t found = 0;
            for (const auto & expected : batch.rows)
            {
                const auto key = std::make_tuple(expected.part_key, expected.id);
                known_keys.insert(key);
                auto it = actual_by_key.find(key);
                if (it != actual_by_key.end())
                {
                    ++found;
                    if (it->second.front() != expected)
                    {
                        throw std::runtime_error(
                            "RMT_DATA_CORRUPTION (" + context_label + "): row mismatch for batch '" + bid
                            + "' id=" + std::to_string(expected.id));
                    }
                }
            }
            if (batch.acknowledged && found != batch.rows.size())
            {
                throw std::runtime_error(
                    "RMT_DURABILITY_VIOLATION (" + context_label + "): acknowledged"
                    + std::string(batch.quorum_acked ? " QUORUM" : "") + " batch '" + bid
                    + "' lost data (found " + std::to_string(found) + "/" + std::to_string(batch.rows.size()) + " rows)");
            }
            if (batch.ambiguous && found != 0 && found != batch.rows.size())
            {
                throw std::runtime_error(
                    "RMT_ATOMICITY_VIOLATION (" + context_label + "): ambiguous batch '" + bid
                    + "' partially committed (" + std::to_string(found) + "/" + std::to_string(batch.rows.size()) + " rows)");
            }
        }

        for (const auto & [k, _] : actual_by_key)
        {
            if (!known_keys.contains(k))
            {
                throw std::runtime_error(
                    "RMT_PHANTOM_ROW (" + context_label + "): unexpected row (part="
                    + std::to_string(std::get<0>(k)) + ", id=" + std::to_string(std::get<1>(k)) + ")");
            }
        }
    }

    size_t ackedBatchCount() const
    {
        std::lock_guard lock(mu);
        size_t n = 0;
        for (const auto & [_, b] : batches)
            if (b.acknowledged)
                ++n;
        return n;
    }

private:
    mutable std::mutex mu;
    std::map<std::string, RmtBatchRecord> batches;
};

}
