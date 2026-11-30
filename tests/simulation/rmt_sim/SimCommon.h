#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace rmt_sim
{

inline void require(bool condition, const std::string & message)
{
    if (!condition)
        throw std::runtime_error(message);
}

class SimRandom
{
public:
    explicit SimRandom(uint64_t seed_ = 1)
        : seed(seed_)
        , rng(seed_)
    {
    }

    uint64_t nextU64() { return rng(); }
    uint32_t nextU32() { return static_cast<uint32_t>(rng() & 0xFFFFFFFFULL); }

    int64_t rangeInt(int64_t lo, int64_t hi)
    {
        require(lo <= hi, "SimRandom::rangeInt invalid bounds");
        if (lo == hi)
            return lo;
        const uint64_t span = static_cast<uint64_t>(hi - lo) + 1ULL;
        return lo + static_cast<int64_t>(rng() % span);
    }

    int64_t nextInt(int64_t lo, int64_t hi) { return rangeInt(lo, hi); }

    size_t rangeSize(size_t lo, size_t hi)
    {
        require(lo <= hi, "SimRandom::rangeSize invalid bounds");
        if (lo == hi)
            return lo;
        return lo + static_cast<size_t>(rng() % (hi - lo + 1));
    }

    double unit()
    {
        return static_cast<double>(rng() >> 11) * (1.0 / 9007199254740992.0);
    }

    bool chance(double probability)
    {
        if (probability <= 0.0)
            return false;
        if (probability >= 1.0)
            return true;
        return unit() < probability;
    }

    template <typename T>
    const T & pick(const std::vector<T> & items)
    {
        require(!items.empty(), "SimRandom::pick on empty vector");
        return items[rangeSize(0, items.size() - 1)];
    }

    uint64_t getSeed() const { return seed; }

private:
    uint64_t seed;
    std::mt19937_64 rng;
};

/// Thread-safe `SOMETIMES` feature-coverage tracker across Keeper, Interserver, Zero-Copy S3, and RMT workloads.
class CoverageTracker
{
public:
    void hit(const std::string & name, uint64_t delta = 1)
    {
        std::lock_guard lock(mu);
        counts[name] += delta;
    }

    uint64_t get(const std::string & name) const
    {
        std::lock_guard lock(mu);
        auto it = counts.find(name);
        return it == counts.end() ? 0 : it->second;
    }

    std::map<std::string, uint64_t> snapshot() const
    {
        std::lock_guard lock(mu);
        return counts;
    }

private:
    mutable std::mutex mu;
    std::map<std::string, uint64_t> counts;
};

struct RmtBuggifyConfig
{
    uint64_t seed = 1;
    int num_replicas = 3;
    std::string scenario = "basic-convergence";

    /// Keeper fault injection
    double ambiguous_commit_prob = 0.0;
    double pre_commit_drop_prob = 0.0;
    std::string fault_path_filter;

    /// Interserver DataPartsExchange fault injection
    double fetch_http_500_prob = 0.0;
    double fetch_truncate_prob = 0.0;

    /// Zero-copy S3 object storage
    bool zero_copy_s3 = false;
    double s3_transient_error_prob = 0.0;

    /// RMT MergeTree settings knobs
    bool compact_parts = true;
    uint64_t min_bytes_for_wide_part = 0;
    uint64_t insert_quorum = 0;
    bool insert_quorum_parallel = true;
    bool select_sequential_consistency = false;
    uint64_t cleanup_delay_period = 1;
    uint64_t old_parts_lifetime = 2;

    void initializeForScenario(SimRandom & rng, const std::string & scenario_name)
    {
        scenario = scenario_name;
        compact_parts = rng.chance(0.5);
        min_bytes_for_wide_part = compact_parts ? (10ULL * 1024ULL * 1024ULL) : 0ULL;

        if (scenario == "dedup-ambiguous-commit")
        {
            ambiguous_commit_prob = 0.25;
            pre_commit_drop_prob = 0.10;
            fault_path_filter = "/blocks/";
        }
        else if (scenario == "session-expiry-chaos")
        {
            ambiguous_commit_prob = 0.05;
            pre_commit_drop_prob = 0.05;
        }
        else if (scenario == "quorum-writes")
        {
            insert_quorum = 2;
            insert_quorum_parallel = rng.chance(0.5);
            select_sequential_consistency = true;
        }
        else if (scenario == "fetch-faults-corrupt-parts")
        {
            fetch_http_500_prob = 0.25;
            fetch_truncate_prob = 0.20;
        }
        else if (scenario == "zero-copy-s3")
        {
            zero_copy_s3 = true;
            s3_transient_error_prob = 0.05;
        }
        else if (scenario == "crash-restart-clone")
        {
            cleanup_delay_period = 1;
            old_parts_lifetime = 1;
        }
    }
};

template <typename Pred>
inline bool waitUntil(int timeout_ms, Pred && pred, int poll_ms = 20)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (pred())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(poll_ms));
    }
    return pred();
}

}
